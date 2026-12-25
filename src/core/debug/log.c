// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// log.c
// Implements the logging framework: the gate registry, settings by class and
// role, epochs, records, declared events, and the text, JSON-lines and record
// sinks.

// A leaf module: it knows nothing of the CPU, the scheduler, the debugger or
// the object tree.  What a record is stamped with (guest time, instruction
// count, pc) and what it says about its source object (path, class, id slot,
// filter mark) comes in through log_set_context_hooks (installed by
// log_context.c).  The core keeps no log data: a record exists for the
// duration of one call and goes to its sinks.

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"

// Alerts and status lines are records of the `log` object's class
LOG_GATE(log)

// === Gates ======================================================================

// Registered gates, in name order
static log_gate_t *s_gates = NULL;

void log_gate_register(log_gate_t *gate) {
    if (!gate || gate->registered)
        return;
    gate->registered = 1;
    // Insert in name order, so listings need no sort
    log_gate_t **pp = &s_gates;
    while (*pp && strcmp((*pp)->name, gate->name) < 0)
        pp = &(*pp)->next;
    gate->next = *pp;
    *pp = gate;
}

void log_foreach_gate(void (*fn)(log_gate_t *gate, void *ud), void *ud) {
    for (log_gate_t *g = s_gates; g; g = g->next)
        fn(g, ud);
}

// True when gate `g` carries class `name`
static bool gate_has_class(const log_gate_t *g, const char *name) {
    for (int i = 0; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        if (strcmp(g->classes[i], name) == 0)
            return true;
    return false;
}

log_gate_t *log_gate_for_class(const char *name) {
    if (!name)
        return NULL;
    for (log_gate_t *g = s_gates; g; g = g->next)
        if (gate_has_class(g, name))
            return g;
    return NULL;
}

bool log_role_known(const char *role) {
    if (!role)
        return false;
    for (log_gate_t *g = s_gates; g; g = g->next)
        if (g->role && strcmp(g->role, role) == 0)
            return true;
    return false;
}

// === Files ======================================================================

// One open log file, shared by every gate that names its path.  Writes are
// buffered (LOG_FILE_BUF bytes): a write per record through the browser's
// OPFS costs a round trip to its I/O thread and slowed the machine a
// hundredfold.  The buffer goes out when it fills, from log_files_poll every
// LOG_FILE_FLUSH_MS, at every log.set, at an epoch, and when the file closes
// (or the process exits).
typedef struct log_file {
    char *path;
    FILE *fp;
    char *buf; // the stream's buffer (setvbuf), freed after fclose
    bool dirty; // written since the last flush
    int users; // gates writing to it
    struct log_file *next;
} log_file_t;

#define LOG_FILE_BUF      (1024 * 1024)
#define LOG_FILE_FLUSH_MS 500.0

static log_file_t *s_files = NULL;

// Writes out every file's buffer
void log_files_flush(void) {
    for (log_file_t *f = s_files; f; f = f->next)
        if (f->dirty) {
            fflush(f->fp);
            f->dirty = false;
        }
}

// The host's monotonic clock in ms
static double host_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void log_files_poll(void) {
    static double s_last_ms;
    if (!s_files)
        return;
    double now = host_now_ms();
    if (now - s_last_ms < LOG_FILE_FLUSH_MS)
        return;
    s_last_ms = now;
    log_files_flush();
}

// The file whose stream is `fp`, or NULL
static log_file_t *file_of(FILE *fp) {
    for (log_file_t *f = s_files; f; f = f->next)
        if (f->fp == fp)
            return f;
    return NULL;
}

// Appends `n` bytes to the log file `fp` (buffered)
static void file_write(FILE *fp, const char *p, size_t n) {
    fwrite(p, 1, n, fp);
    log_file_t *f = file_of(fp);
    if (f)
        f->dirty = true;
}

// The open file for `path`, opened (append) on first use; NULL with errno set
static log_file_t *file_acquire(const char *path) {
    for (log_file_t *f = s_files; f; f = f->next)
        if (strcmp(f->path, path) == 0) {
            f->users++;
            return f;
        }
    FILE *fp = fopen(path, "a");
    if (!fp)
        return NULL;
    static bool s_exit_hooked;
    if (!s_exit_hooked) {
        s_exit_hooked = true;
        atexit(log_files_flush); // quit with a sink open: nothing lost
    }
    log_file_t *f = calloc(1, sizeof *f);
    char *p = strdup(path);
    if (!f || !p) {
        free(f);
        free(p);
        fclose(fp);
        errno = ENOMEM;
        return NULL;
    }
    // A buffer of our own: some C libraries ignore a size without one
    f->buf = malloc(LOG_FILE_BUF);
    if (f->buf)
        setvbuf(fp, f->buf, _IOFBF, LOG_FILE_BUF);
    f->path = p;
    f->fp = fp;
    f->users = 1;
    f->next = s_files;
    s_files = f;
    return f;
}

// Drops one user of the file at `path`; closes it with the last
static void file_release(const char *path) {
    if (!path)
        return;
    for (log_file_t **pp = &s_files; *pp; pp = &(*pp)->next) {
        log_file_t *f = *pp;
        if (strcmp(f->path, path) != 0)
            continue;
        if (--f->users > 0)
            return;
        *pp = f->next;
        fclose(f->fp);
        free(f->buf);
        free(f->path);
        free(f);
        return;
    }
}

// === Settings ======================================================================

// One stored setting, by class name or role tag
typedef struct setting {
    char *key;
    bool is_role;
    int level; // -1: none
    int to_stdout, timestamp, show_pc, jsonl; // -1: none
    char *file; // NULL: none ("off" is stored as none)
    struct setting *next;
} setting_t;

static setting_t *s_settings = NULL;

// The stored setting for (key, is_role), made when `create`
static setting_t *setting_find(const char *key, bool is_role, bool create) {
    setting_t **pp = &s_settings;
    for (; *pp; pp = &(*pp)->next)
        if ((*pp)->is_role == is_role && strcmp((*pp)->key, key) == 0)
            return *pp;
    if (!create)
        return NULL;
    setting_t *s = calloc(1, sizeof *s);
    if (!s || !(s->key = strdup(key))) {
        free(s);
        return NULL;
    }
    s->is_role = is_role;
    s->level = s->to_stdout = s->timestamp = s->show_pc = s->jsonl = -1;
    // Keep class settings before role settings, each in key order
    pp = &s_settings;
    while (*pp && ((*pp)->is_role < is_role || ((*pp)->is_role == is_role && strcmp((*pp)->key, key) < 0)))
        pp = &(*pp)->next;
    s->next = *pp;
    *pp = s;
    return s;
}

// True when the setting holds nothing any more
static bool setting_empty(const setting_t *s) {
    return s->level < 0 && s->to_stdout < 0 && s->timestamp < 0 && s->show_pc < 0 && s->jsonl < 0 && !s->file;
}

// Removes empty settings
static void settings_prune(void) {
    for (setting_t **pp = &s_settings; *pp;) {
        setting_t *s = *pp;
        if (setting_empty(s)) {
            *pp = s->next;
            free(s->key);
            free(s->file);
            free(s);
        } else
            pp = &s->next;
    }
}

// Resolves one integer field of gate `g`: a class setting over a role
// setting over `dflt`.  `off` is the field's offset in setting_t.
static int resolve_int(const log_gate_t *g, size_t off, int dflt, log_origin_t *origin) {
    // Class settings: any class the gate carries (a shared gate is set by any)
    for (setting_t *s = s_settings; s; s = s->next) {
        int v = *(int *)((char *)s + off);
        if (!s->is_role && v >= 0 && gate_has_class(g, s->key)) {
            if (origin)
                *origin = LOG_ORIGIN_CLASS;
            return v;
        }
    }
    if (g->role)
        for (setting_t *s = s_settings; s; s = s->next) {
            int v = *(int *)((char *)s + off);
            if (s->is_role && v >= 0 && strcmp(s->key, g->role) == 0) {
                if (origin)
                    *origin = LOG_ORIGIN_ROLE;
                return v;
            }
        }
    if (origin)
        *origin = LOG_ORIGIN_DEFAULT;
    return dflt;
}

// The file path that applies to gate `g`, or NULL
static const char *resolve_file(const log_gate_t *g) {
    for (setting_t *s = s_settings; s; s = s->next)
        if (!s->is_role && s->file && gate_has_class(g, s->key))
            return s->file;
    if (g->role)
        for (setting_t *s = s_settings; s; s = s->next)
            if (s->is_role && s->file && strcmp(s->key, g->role) == 0)
                return s->file;
    return NULL;
}

// Writes the settings into gate `g`'s fields.  -1 with errno when a file
// cannot be opened (the gate keeps its previous file then).
static int gate_resolve(log_gate_t *g) {
    log_origin_t origin = LOG_ORIGIN_DEFAULT;
    g->level = resolve_int(g, offsetof(setting_t, level), g->default_level, &origin);
    g->origin = (uint8_t)origin;
    g->to_stdout = (uint8_t)resolve_int(g, offsetof(setting_t, to_stdout), 1, NULL);
    g->timestamp = (uint8_t)resolve_int(g, offsetof(setting_t, timestamp), 0, NULL);
    g->show_pc = (uint8_t)resolve_int(g, offsetof(setting_t, show_pc), 0, NULL);
    g->jsonl = (uint8_t)resolve_int(g, offsetof(setting_t, jsonl), 0, NULL);
    const char *want = resolve_file(g);
    if (want && g->file_path && strcmp(want, g->file_path) == 0)
        return 0;
    if (!want && !g->file_path)
        return 0;
    log_file_t *f = NULL;
    if (want && !(f = file_acquire(want)))
        return -1;
    file_release(g->file_path);
    g->file_fp = f ? f->fp : NULL;
    g->file_path = f ? f->path : NULL;
    return 0;
}

// Copies the given fields of `in` into the stored setting `s`: all of them,
// or (a file that cannot be opened, no memory) none
static int setting_apply(setting_t *s, const log_setting_t *in) {
    // The file first, so a bad path is an error at log.set that changes nothing
    char *file = NULL;
    bool file_given = in->file != NULL;
    if (file_given && strcmp(in->file, "off") != 0 && *in->file) {
        log_file_t *f = file_acquire(in->file);
        if (!f)
            return -1;
        file = strdup(in->file);
        file_release(in->file); // the gates take their own reference
        if (!file) {
            errno = ENOMEM;
            return -1;
        }
    }
    if (file_given) {
        free(s->file);
        s->file = file;
    }
    if (in->level == LOG_LEVEL_INHERIT)
        s->level = -1;
    else if (in->level >= 0)
        s->level = in->level;
    if (in->to_stdout >= 0)
        s->to_stdout = in->to_stdout;
    if (in->timestamp >= 0)
        s->timestamp = in->timestamp;
    if (in->show_pc >= 0)
        s->show_pc = in->show_pc;
    if (in->jsonl >= 0)
        s->jsonl = in->jsonl;
    return 0;
}

// Resolves every gate; -1 when a file could not be opened.  What the files
// hold so far goes out first: a log.set is a point a reader may look.
static int gates_resolve_all(void) {
    log_files_flush();
    int rc = 0;
    for (log_gate_t *g = s_gates; g; g = g->next)
        if (gate_resolve(g) != 0)
            rc = -1;
    settings_prune();
    return rc;
}

int log_set_class(const char *name, const log_setting_t *in) {
    if (!name || !log_gate_for_class(name)) {
        errno = EINVAL;
        return -1;
    }
    setting_t *s = setting_find(name, false, true);
    if (!s) {
        errno = ENOMEM;
        return -1;
    }
    if (setting_apply(s, in) != 0) {
        int err = errno;
        settings_prune(); // a setting made for this call and left empty
        errno = err;
        return -1;
    }
    return gates_resolve_all();
}

int log_set_role(const char *role, const log_setting_t *in) {
    if (!log_role_known(role)) {
        errno = EINVAL;
        return -1;
    }
    setting_t *s = setting_find(role, true, true);
    if (!s) {
        errno = ENOMEM;
        return -1;
    }
    if (setting_apply(s, in) != 0) {
        int err = errno;
        settings_prune(); // a setting made for this call and left empty
        errno = err;
        return -1;
    }
    return gates_resolve_all();
}

void log_foreach_setting(void (*fn)(const log_setting_view_t *s, void *ud), void *ud) {
    for (setting_t *s = s_settings; s; s = s->next) {
        log_setting_view_t v = {.key = s->key,
                                .is_role = s->is_role,
                                .level = s->level,
                                .to_stdout = s->to_stdout,
                                .timestamp = s->timestamp,
                                .show_pc = s->show_pc,
                                .jsonl = s->jsonl,
                                .file = s->file};
        fn(&v, ud);
    }
}

void log_reset_settings(void) {
    while (s_settings) {
        setting_t *s = s_settings;
        s_settings = s->next;
        free(s->key);
        free(s->file);
        free(s);
    }
    gates_resolve_all();
    log_filter_clear();
}

// === Instance filter =================================================================

static char *s_filter_paths[LOG_FILTER_MAX];
static int s_filter_n = 0;
// The filter's generation: an object is marked when its mark equals it.
// Clearing bumps it, which unmarks every object -- live or detached, before
// or across a machine epoch -- without a walk of the tree.
static uint32_t s_filter_gen = 1;

uint32_t log_filter_generation(void) {
    return s_filter_gen;
}

void log_filter_add_gate(log_gate_t *gate) {
    if (gate)
        gate->filtered = 1;
}

bool log_filter_add_path(const char *path) {
    if (s_filter_n >= LOG_FILTER_MAX || !path)
        return false;
    s_filter_paths[s_filter_n++] = strdup(path);
    return true;
}

void log_filter_clear(void) {
    for (log_gate_t *g = s_gates; g; g = g->next)
        g->filtered = 0;
    for (int i = 0; i < s_filter_n; i++)
        free(s_filter_paths[i]);
    s_filter_n = 0;
    // Every earlier mark stops counting (0 is never a generation)
    if (++s_filter_gen == 0)
        s_filter_gen = 1;
}

int log_filter_count(void) {
    return s_filter_n;
}

const char *log_filter_path(int i) {
    return (i >= 0 && i < s_filter_n) ? s_filter_paths[i] : NULL;
}

// === Context, sinks, epochs ==============================================================

static const log_context_hooks_t *s_hooks = NULL;

void log_set_context_hooks(const log_context_hooks_t *hooks) {
    s_hooks = hooks;
}

// Optional replacement for stdout (the to_stdout gates). Not set by default.
static log_sink_fn s_stdout_fn = NULL;
static void *s_stdout_user = NULL;

void log_set_stdout_sink(log_sink_fn fn, void *user) {
    s_stdout_fn = fn;
    s_stdout_user = user;
}

static const log_record_sink_t *s_rec_sink = NULL;
static void *s_rec_user = NULL;

void log_set_record_sink(const log_record_sink_t *sink, void *user) {
    s_rec_sink = sink;
    s_rec_user = user;
}

// The current epoch (1 from start) and the id counters within it
static uint32_t s_epoch = 1;
static uint32_t s_next_site_id = 1;
static uint32_t s_next_source_id = 1;

uint32_t log_epoch(void) {
    return s_epoch;
}

// Writes `line` (no newline) plus a newline to every distinct JSON-lines file
static void jsonl_broadcast(const char *line) {
    for (log_file_t *f = s_files; f; f = f->next) {
        bool any = false;
        for (log_gate_t *g = s_gates; g && !any; g = g->next)
            any = g->jsonl && g->file_fp == f->fp;
        if (any) {
            fputs(line, f->fp);
            fputc('\n', f->fp);
            fflush(f->fp);
            f->dirty = false;
        }
    }
}

void log_epoch_begin(void) {
    s_epoch++;
    s_next_site_id = 1;
    s_next_source_id = 1;
    log_filter_clear();
    if (s_rec_sink && s_rec_sink->epoch)
        s_rec_sink->epoch(s_epoch, s_rec_user);
    char line[48];
    snprintf(line, sizeof line, "{\"epoch\":%u}", (unsigned)s_epoch);
    jsonl_broadcast(line);
    log_files_flush(); // the text files too: the old machine's lines are complete
}

// Spans: ids from one counter, never 0
static uint32_t s_next_span = 1;

uint32_t log_span_new(void) {
    uint32_t id = s_next_span++;
    if (s_next_span == 0)
        s_next_span = 1;
    return id;
}

// === Indentation ==========================================================================

#define LOG_MAX_INDENT_SPACES 64
static int s_indent_spaces = 0;

void log_indent_set(int spaces) {
    s_indent_spaces = spaces < 0 ? 0 : spaces > LOG_MAX_INDENT_SPACES ? LOG_MAX_INDENT_SPACES : spaces;
}

int log_indent_get(void) {
    return s_indent_spaces;
}

void log_indent_adjust(int delta) {
    if (delta)
        log_indent_set(s_indent_spaces + delta);
}

// === Line buffers =========================================================================

// A line being composed: it starts in the caller's stack buffer and moves to
// the heap only when a line outgrows it, so no line is clipped
typedef struct {
    char *p; // text, always NUL-terminated
    size_t len; // characters in p, excluding the NUL
    size_t cap; // bytes available at p
    bool heap; // p was malloc'd (and must be freed)
    bool truncated; // an allocation failed and text was dropped
} line_buf_t;

#define LB_INIT(stack) {.p = (stack), .len = 0, .cap = sizeof(stack), .heap = false, .truncated = false}

// Makes room for `need` more characters plus the NUL; false on OOM
static bool lb_reserve(line_buf_t *b, size_t need) {
    if (b->len + need + 1 <= b->cap)
        return true;
    size_t cap = b->cap * 2;
    while (cap < b->len + need + 1)
        cap *= 2;
    char *np = b->heap ? (char *)realloc(b->p, cap) : (char *)malloc(cap);
    if (!np)
        return false;
    // Leaving the stack buffer: carry over what was composed so far
    if (!b->heap)
        memcpy(np, b->p, b->len + 1);
    b->p = np;
    b->cap = cap;
    b->heap = true;
    return true;
}

// Appends n characters of s (clipped, and flagged, if memory runs out)
static void lb_append(line_buf_t *b, const char *s, size_t n) {
    if (!lb_reserve(b, n)) {
        n = b->cap - b->len - 1;
        b->truncated = true;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

// Appends a NUL-terminated string
static void lb_puts(line_buf_t *b, const char *s) {
    lb_append(b, s, strlen(s));
}

// Appends printf-formatted text; false on a formatting error
static bool lb_vappendf(line_buf_t *b, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    size_t room = b->cap - b->len;
    int n = vsnprintf(b->p + b->len, room, fmt, ap);
    bool ok = n >= 0;
    if (!ok) {
        b->p[b->len] = '\0'; // drop whatever a failed vsnprintf left
    } else if ((size_t)n < room) {
        b->len += (size_t)n; // fitted first time (the common case)
    } else if (lb_reserve(b, (size_t)n)) {
        // Too long for the buffer: grow to the exact size and format again
        vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap2);
        b->len += (size_t)n;
    } else {
        b->len = b->cap - 1; // OOM: keep the clipped text vsnprintf wrote
        b->truncated = true;
    }
    va_end(ap2);
    return ok;
}

// Appends printf-formatted text (prefix pieces; cannot fail to format)
static void lb_appendf(line_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lb_appendf(line_buf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    lb_vappendf(b, fmt, ap);
    va_end(ap);
}

// Appends `v` in decimal (the per-record fields: no printf on the hot path)
static void lb_u64(line_buf_t *b, uint64_t v) {
    char tmp[20];
    size_t n = 0;
    do {
        tmp[sizeof tmp - 1 - n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    lb_append(b, tmp + sizeof tmp - n, n);
}

// Appends `v` in decimal, signed
static void lb_i64(line_buf_t *b, int64_t v) {
    if (v < 0) {
        lb_append(b, "-", 1);
        lb_u64(b, (uint64_t)0 - (uint64_t)v);
    } else
        lb_u64(b, (uint64_t)v);
}

// Appends "0x" and `v` in lowercase hex, at least `digits` digits
static void lb_hex(line_buf_t *b, uint64_t v, int digits) {
    static const char hex[] = "0123456789abcdef";
    char tmp[2 + 16];
    int n = 0;
    while ((v || n < digits) && n < 16) {
        tmp[sizeof tmp - 1 - n++] = hex[v & 15];
        v >>= 4;
    }
    if (n == 0)
        tmp[sizeof tmp - 1 - n++] = '0';
    tmp[sizeof tmp - 1 - n++] = 'x';
    tmp[sizeof tmp - 1 - n++] = '0';
    lb_append(b, tmp + sizeof tmp - n, (size_t)n);
}

static void lb_free(line_buf_t *b) {
    if (b->heap)
        free(b->p);
}

// Sixty-four spaces, sliced for the indent (no per-line memset)
#define LOG_SPACES8 "        "
static const char k_indent_spaces[] =
    LOG_SPACES8 LOG_SPACES8 LOG_SPACES8 LOG_SPACES8 LOG_SPACES8 LOG_SPACES8 LOG_SPACES8 LOG_SPACES8;
#undef LOG_SPACES8
_Static_assert(sizeof(k_indent_spaces) == LOG_MAX_INDENT_SPACES + 1, "indent source must cover the clamp");

// === JSON ==================================================================================

size_t log_json_escape(char *out, const char *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        char esc = 0;
        switch (c) {
        case '"':
            esc = '"';
            break;
        case '\\':
            esc = '\\';
            break;
        case '\n':
            esc = 'n';
            break;
        case '\r':
            esc = 'r';
            break;
        case '\t':
            esc = 't';
            break;
        default:
            break;
        }
        if (esc) {
            if (out) {
                out[o] = '\\';
                out[o + 1] = esc;
            }
            o += 2;
        } else if (c < 0x20) {
            if (out) {
                memcpy(out + o, "\\u00", 4);
                out[o + 4] = hex[c >> 4];
                out[o + 5] = hex[c & 15];
            }
            o += 6;
        } else {
            if (out)
                out[o] = (char)c;
            o++;
        }
    }
    return o;
}

// Appends `s` (n bytes) as a quoted JSON string
static void lb_json_str(line_buf_t *b, const char *s, size_t n) {
    size_t need = log_json_escape(NULL, s, n);
    lb_append(b, "\"", 1);
    if (lb_reserve(b, need)) {
        log_json_escape(b->p + b->len, s, n);
        b->len += need;
        b->p[b->len] = '\0';
    }
    lb_append(b, "\"", 1);
}

// === Field rendering ========================================================================

// Appends field value `v` of field `f` as text (`json`: as a JSON value)
static void lb_field(line_buf_t *b, const log_field_t *f, const log_fval_t *v, bool json) {
    static const char digits[] = "0123456789abcdef";
    switch (f->type) {
    case LOG_FT_U32:
    case LOG_FT_U64:
        if (f->flags & LOG_FF_HEX) {
            if (json)
                lb_append(b, "\"", 1);
            lb_hex(b, v->u, f->width * 2);
            if (json)
                lb_append(b, "\"", 1);
        } else
            lb_u64(b, v->u);
        break;
    case LOG_FT_I32:
    case LOG_FT_I64:
        lb_i64(b, v->i);
        break;
    case LOG_FT_F64:
        lb_appendf(b, "%.17g", v->f);
        break;
    case LOG_FT_BOOL:
        lb_puts(b, v->u ? "true" : "false");
        break;
    case LOG_FT_ENUM: {
        // The name, when the table has one for the index
        const char *name = NULL;
        if (f->names)
            for (uint64_t i = 0; f->names[i]; i++)
                if (i == v->u) {
                    name = f->names[i];
                    break;
                }
        if (name && json)
            lb_json_str(b, name, strlen(name));
        else if (name)
            lb_puts(b, name);
        else
            lb_u64(b, v->u);
        break;
    }
    case LOG_FT_STR:
        if (json)
            lb_json_str(b, v->s ? v->s : "", v->len);
        else
            lb_append(b, v->s ? v->s : "", v->len);
        break;
    case LOG_FT_BYTES: {
        if (json)
            lb_append(b, "\"", 1);
        const uint8_t *p = (const uint8_t *)v->p;
        for (size_t i = 0; p && i < v->len; i++) {
            char h[2] = {digits[p[i] >> 4], digits[p[i] & 15]};
            lb_append(b, h, 2);
        }
        if (json)
            lb_append(b, "\"", 1);
        break;
    }
    default:
        lb_puts(b, json ? "null" : "?");
        break;
    }
}

// Appends the event's template with {field} replaced by the field's value
static void lb_template(line_buf_t *b, const log_event_t *ev, const log_fval_t *vals) {
    const char *t = ev->tmpl ? ev->tmpl : ev->name;
    while (*t) {
        const char *open = strchr(t, '{');
        if (!open) {
            lb_puts(b, t);
            break;
        }
        lb_append(b, t, (size_t)(open - t));
        const char *close = strchr(open, '}');
        if (!close) {
            lb_puts(b, open);
            break;
        }
        size_t n = (size_t)(close - open - 1);
        bool found = false;
        for (int i = 0; i < ev->nfields; i++)
            if (strlen(ev->fields[i].name) == n && memcmp(ev->fields[i].name, open + 1, n) == 0) {
                lb_field(b, &ev->fields[i], &vals[i], false);
                found = true;
                break;
            }
        if (!found)
            lb_append(b, open, n + 2);
        t = close + 1;
    }
}

// === Records ================================================================================

// The class a record names: its source's class when that is one of its
// gate's classes (a shared gate: a ppc604 among ppc601/ppc604/ppc750), else
// the gate's first class -- the class levels are set on.  A source of another
// class (a SCSI target's bay, on whose behalf the bus logs) never names it.
static const char *record_class(const log_record_t *r) {
    const log_gate_t *g = r->gate;
    const char *cls = (r->src && s_hooks && s_hooks->source_class) ? s_hooks->source_class(r->src) : NULL;
    if (cls && gate_has_class(g, cls))
        return cls;
    return log_gate_class(g);
}

// The site's file relative to src/ ("core/peripherals/scsi_bus.c")
const char *log_site_file(const log_site_t *site) {
    const char *f = site && site->file ? site->file : "?";
    const char *s = strstr(f, "src/");
    return s ? s + 4 : f;
}

// Appends the record's JSON-lines object (no newline) to `b`
static void lb_record_jsonl(line_buf_t *b, const log_record_t *r) {
    lb_appendf(b, "{\"t\":%.1f,\"i\":", r->time_ns);
    lb_u64(b, r->instr);
    if (r->pc) {
        lb_puts(b, ",\"pc\":\"");
        lb_hex(b, r->pc, 8);
        lb_append(b, "\"", 1);
    }
    if (r->src && s_hooks && s_hooks->source_path) {
        char path[256];
        s_hooks->source_path(r->src, path, sizeof path);
        lb_puts(b, ",\"src\":");
        lb_json_str(b, path, strlen(path));
    }
    const char *cls = record_class(r);
    lb_puts(b, ",\"cls\":");
    lb_json_str(b, cls, strlen(cls));
    if (r->site) {
        lb_puts(b, ",\"site\":\"");
        lb_puts(b, log_site_file(r->site));
        lb_append(b, ":", 1);
        lb_i64(b, r->site->line);
        lb_append(b, "\"", 1);
    }
    if (r->event) {
        lb_puts(b, ",\"ev\":");
        lb_json_str(b, r->event->name, strlen(r->event->name));
    }
    lb_puts(b, ",\"lv\":");
    lb_i64(b, r->level);
    if (r->span) {
        lb_puts(b, ",\"span\":");
        lb_u64(b, r->span);
    }
    if (r->parent) {
        lb_puts(b, ",\"parent\":");
        lb_u64(b, r->parent);
    }
    if (r->event && r->event->nfields) {
        lb_puts(b, ",\"f\":{");
        for (int i = 0; i < r->event->nfields; i++) {
            if (i)
                lb_append(b, ",", 1);
            lb_json_str(b, r->event->fields[i].name, strlen(r->event->fields[i].name));
            lb_append(b, ":", 1);
            lb_field(b, &r->event->fields[i], &r->fields[i], true);
        }
        lb_append(b, "}", 1);
    } else if (r->text) {
        lb_puts(b, ",\"msg\":");
        lb_json_str(b, r->text, r->text_len);
    }
    lb_append(b, "}", 1);
}

char *log_record_jsonl(const log_record_t *r) {
    char stack[512];
    line_buf_t b = LB_INIT(stack);
    stack[0] = '\0';
    lb_record_jsonl(&b, r);
    return b.heap ? b.p : strdup(b.p);
}

// Renders the console line: "[class path] level [@count] [PC=...] <indent>text\n"
static void render_line(line_buf_t *b, const log_record_t *r) {
    const char *cls = record_class(r);
    lb_appendf(b, "[%s", cls);
    if (r->src && s_hooks && s_hooks->source_path) {
        char path[256];
        s_hooks->source_path(r->src, path, sizeof path);
        if (path[0])
            lb_appendf(b, " %s", path);
    }
    lb_appendf(b, "] %d", r->level);
    if (r->gate->timestamp)
        lb_appendf(b, " @%llu", (unsigned long long)r->instr);
    if (r->gate->show_pc) {
        char pcstr[48] = "PC=00000000";
        if (s_hooks && s_hooks->format_pc)
            s_hooks->format_pc(pcstr, sizeof(pcstr));
        lb_appendf(b, " %s", pcstr);
    }
    lb_append(b, " ", 1);
    if (s_indent_spaces > 0)
        lb_append(b, k_indent_spaces, (size_t)s_indent_spaces);
    lb_append(b, r->text ? r->text : "", r->text_len);
    lb_append(b, "\n", 1);
}

// The record's source id in this epoch, defining it to the record sink on
// first use (0: no source)
static uint32_t source_id(struct object *src) {
    if (!src || !s_hooks || !s_hooks->source_slot)
        return 0;
    uint32_t *slot = s_hooks->source_slot(src);
    if (!slot)
        return 0;
    if (slot[0] && slot[1] == s_epoch)
        return slot[0];
    slot[0] = s_next_source_id++;
    slot[1] = s_epoch;
    if (s_rec_sink && s_rec_sink->define_source) {
        char path[256] = "";
        if (s_hooks->source_path)
            s_hooks->source_path(src, path, sizeof path);
        const char *cls = s_hooks->source_class ? s_hooks->source_class(src) : NULL;
        s_rec_sink->define_source(slot[0], path, cls ? cls : "", s_rec_user);
    }
    return slot[0];
}

// The record's site id in this epoch, defining it on first use
static uint32_t site_id(const log_record_t *r) {
    log_site_t *site = r->site;
    if (site->id && site->epoch == s_epoch)
        return site->id;
    site->id = s_next_site_id++;
    site->epoch = s_epoch;
    if (s_rec_sink && s_rec_sink->define_site)
        s_rec_sink->define_site(site->id, site, r->gate, r->event, r->level, s_rec_user);
    return site->id;
}

// Fills the record's clocks from the context
static void stamp(log_record_t *r) {
    r->instr = (s_hooks && s_hooks->instr_count) ? s_hooks->instr_count() : 0;
    r->time_ns = (s_hooks && s_hooks->time_ns) ? s_hooks->time_ns() : 0.0;
    r->pc = (s_hooks && s_hooks->pc) ? s_hooks->pc() : 0;
}

// True when a text sink wants this record's line
static bool wants_text(const log_gate_t *g) {
    return g->to_stdout || (g->file_fp && !g->jsonl) || (s_hooks && s_hooks->observing && s_hooks->observing()) ||
           (s_rec_sink && s_rec_sink->wants_text);
}

// Hands a stamped record (text rendered when wanted) to every sink
static void dispatch(log_record_t *r) {
    log_gate_t *g = r->gate;
    bool line_wanted =
        g->to_stdout || (g->file_fp && !g->jsonl) || (s_hooks && s_hooks->observing && s_hooks->observing());
    if (line_wanted) {
        char stack[768];
        line_buf_t b = LB_INIT(stack);
        stack[0] = '\0';
        render_line(&b, r);
        if (b.truncated && b.cap >= 5)
            memcpy(b.p + b.cap - 5, "...\n", 5);
        if (g->to_stdout) {
            if (s_stdout_fn)
                s_stdout_fn(b.p, s_stdout_user);
            else {
                fputs(b.p, stdout);
                fflush(stdout);
            }
        }
        if (g->file_fp && !g->jsonl)
            file_write(g->file_fp, b.p, b.len);
        if (s_hooks && s_hooks->observing && s_hooks->observing() && s_hooks->observe_line)
            s_hooks->observe_line(b.p);
        lb_free(&b);
    }
    if (g->file_fp && g->jsonl) {
        char stack[768];
        line_buf_t b = LB_INIT(stack);
        stack[0] = '\0';
        lb_record_jsonl(&b, r);
        lb_append(&b, "\n", 1);
        file_write(g->file_fp, b.p, b.len);
        lb_free(&b);
    }
    if (s_rec_sink && s_rec_sink->record) {
        uint32_t sid = site_id(r);
        uint32_t src = source_id(r->src);
        s_rec_sink->record(r, sid, src, s_rec_user);
    }
}

// True when the instance filter drops this record
static bool filtered_out(const log_gate_t *g, struct object *src) {
    return g->filtered && src && s_hooks && s_hooks->source_marked && !s_hooks->source_marked(src);
}

void log_site_vemit(log_gate_t *gate, log_site_t *site, struct object *src, int level, const char *fmt, va_list ap) {
    if (!gate || level > gate->level || filtered_out(gate, src))
        return;
    char stack[512];
    line_buf_t t = LB_INIT(stack);
    stack[0] = '\0';
    if (!lb_vappendf(&t, fmt ? fmt : "", ap)) {
        lb_free(&t);
        return;
    }
    log_record_t r = {.gate = gate, .src = src, .site = site, .level = level, .text = t.p, .text_len = t.len};
    stamp(&r);
    dispatch(&r);
    lb_free(&t);
}

void log_site_emit(log_gate_t *gate, log_site_t *site, struct object *src, int level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_site_vemit(gate, site, src, level, fmt, ap);
    va_end(ap);
}

// === Declared events ===========================================================================

static log_event_t *s_events = NULL;
static log_event_t **s_events_tail = &s_events;

void log_event_register(log_event_t *ev) {
    if (!ev || ev->next || s_events_tail == &ev->next)
        return;
    *s_events_tail = ev;
    s_events_tail = &ev->next;
}

void log_event_unregister(log_event_t *ev) {
    log_event_t **pp = &s_events;
    for (; *pp; pp = &(*pp)->next)
        if (*pp == ev) {
            *pp = ev->next;
            if (s_events_tail == &ev->next)
                s_events_tail = pp;
            ev->next = NULL;
            return;
        }
}

void log_foreach_event(void (*fn)(const log_event_t *ev, void *ud), void *ud) {
    for (const log_event_t *e = s_events; e; e = e->next)
        fn(e, ud);
}

void log_event_vcollect(const log_event_t *ev, log_fval_t *vals, va_list ap) {
    memset(vals, 0, sizeof(log_fval_t) * LOG_EVENT_MAX_FIELDS);
    for (int i = 0; i < ev->nfields; i++) {
        switch (ev->fields[i].type) {
        case LOG_FT_U32:
        case LOG_FT_ENUM:
            vals[i].u = va_arg(ap, unsigned int);
            break;
        case LOG_FT_BOOL:
            vals[i].u = va_arg(ap, int) != 0;
            break;
        case LOG_FT_I32:
            vals[i].i = va_arg(ap, int);
            break;
        case LOG_FT_U64:
            vals[i].u = va_arg(ap, unsigned long long);
            break;
        case LOG_FT_I64:
            vals[i].i = va_arg(ap, long long);
            break;
        case LOG_FT_F64:
            vals[i].f = va_arg(ap, double);
            break;
        case LOG_FT_STR:
            vals[i].s = va_arg(ap, const char *);
            vals[i].len = vals[i].s ? strlen(vals[i].s) : 0;
            break;
        case LOG_FT_BYTES:
            vals[i].p = va_arg(ap, const void *);
            vals[i].len = va_arg(ap, size_t);
            break;
        default:
            break;
        }
    }
}

uint32_t log_event_emit(log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, ...) {
    if (!ev || filtered_out(ev->gate, src))
        return span;
    // Collect the field values in declaration order
    log_fval_t vals[LOG_EVENT_MAX_FIELDS];
    va_list ap;
    va_start(ap, parent);
    log_event_vcollect(ev, vals, ap);
    va_end(ap);
    return log_event_emitv(ev, src, span, parent, -1, vals);
}

uint32_t log_event_emitv(log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, int level,
                         const log_fval_t *vals) {
    if (!ev || filtered_out(ev->gate, src))
        return span;
    // A begin takes a new span id unless it repeats one (a retransmission);
    // an end closes the one it was given
    uint32_t own = span;
    if (ev->kind == LOG_BEGIN && !span)
        own = log_span_new();
    log_record_t r = {.gate = ev->gate,
                      .src = src,
                      .site = &ev->site,
                      .event = ev,
                      .span = own,
                      .parent = parent,
                      .level = level >= 0 ? level : ev->level,
                      .fields = vals};
    stamp(&r);
    // The text, only when a sink reads text
    char stack[512];
    line_buf_t t = LB_INIT(stack);
    stack[0] = '\0';
    if (wants_text(ev->gate)) {
        lb_template(&t, ev, vals);
        r.text = t.p;
        r.text_len = t.len;
    }
    dispatch(&r);
    lb_free(&t);
    return own;
}

// === Hex dumps ===================================================================================

void log_hex(log_gate_t *gate, struct object *src, int level, const char *tag, const void *data, size_t len,
             size_t max) {
    if (!gate || level > gate->level)
        return;
    static log_site_t hex_site = {__FILE__, __LINE__, "%s", 0, 0};
    const uint8_t *b = (const uint8_t *)data;
    tag = tag ? tag : "HEX";
    if (!b || len == 0) {
        log_site_emit(gate, &hex_site, src, level, "%s: <empty>", tag);
        return;
    }
    static const char digits[] = "0123456789ABCDEF";
    if (max) {
        // One line: the first `max` bytes, then an ellipsis for the rest
        size_t n = len < max ? len : max;
        char *line = malloc(3 * n + 8);
        if (!line)
            return;
        size_t o = 0;
        for (size_t i = 0; i < n; i++) {
            line[o++] = digits[b[i] >> 4];
            line[o++] = digits[b[i] & 15];
            if (i + 1 < n)
                line[o++] = ' ';
        }
        if (n < len)
            o += (size_t)snprintf(line + o, 8, " …");
        line[o] = '\0';
        log_site_emit(gate, &hex_site, src, level, "%s (%zu bytes): %s", tag, len, line);
        free(line);
        return;
    }
    // Rows of 16: "XX " per byte (blank past the end), a gap after the 8th,
    // then the bytes as ASCII
    for (size_t off = 0; off < len; off += 16) {
        size_t n = (len - off) < 16 ? (len - off) : 16;
        char hexbuf[3 * 16 + 1 + 1], asciibuf[16 + 1];
        size_t hp = 0;
        for (size_t i = 0; i < 16; i++) {
            if (i < n) {
                hexbuf[hp++] = digits[b[off + i] >> 4];
                hexbuf[hp++] = digits[b[off + i] & 15];
            } else {
                hexbuf[hp++] = ' ';
                hexbuf[hp++] = ' ';
            }
            hexbuf[hp++] = ' ';
            if (i == 7)
                hexbuf[hp++] = ' ';
        }
        hexbuf[hp] = '\0';
        for (size_t i = 0; i < n; i++) {
            uint8_t c = b[off + i];
            asciibuf[i] = (c >= 32 && c <= 126) ? (char)c : '.';
        }
        asciibuf[n] = '\0';
        log_site_emit(gate, &hex_site, src, level, "%04zx: %s | %s", off, hexbuf, asciibuf);
    }
}

// === Alerts and status lines ======================================================================

// Alerts raised so far (every log_alert call, folded ones not counted)
static unsigned long s_alert_total;

unsigned long log_alert_total(void) {
    return s_alert_total;
}

// The banner's rule line
#define LOG_ALERT_RULE "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n"

// An ungated record of the `log` class, for the Logs view and the debug trace
// (not the console: the caller prints its own form there)
static void emit_ungated(log_site_t *site, const char *text, size_t len) {
    log_record_t r = {.gate = &log_gate_log, .site = site, .level = 0, .text = text, .text_len = len};
    stamp(&r);
    if (s_hooks && s_hooks->observing && s_hooks->observing() && s_hooks->observe_line) {
        char stack[768];
        line_buf_t b = LB_INIT(stack);
        stack[0] = '\0';
        render_line(&b, &r);
        s_hooks->observe_line(b.p);
        lb_free(&b);
    }
    if (s_rec_sink && s_rec_sink->record)
        s_rec_sink->record(&r, site_id(&r), 0, s_rec_user);
}

// Raises an alert: a banner on the console and one record in the Logs view,
// with no level gate.
void log_alert(const char *site, unsigned count, const char *fmt, ...) {
    static log_site_t alert_site = {__FILE__, __LINE__, "alert", 0, 0};
    s_alert_total++;

    // The message body, composed once for both forms
    char stack[512];
    line_buf_t msg = LB_INIT(stack);
    stack[0] = '\0';
    va_list ap;
    va_start(ap, fmt);
    bool ok = lb_vappendf(&msg, fmt ? fmt : "", ap);
    va_end(ap);
    if (!ok)
        lb_append(&msg, "(unformattable alert)", 21);

    // Where the machine was: instruction count and PC, when the hooks know
    unsigned long long instr = (s_hooks && s_hooks->instr_count) ? s_hooks->instr_count() : 0;
    char pcstr[48] = "PC=?";
    if (s_hooks && s_hooks->format_pc)
        s_hooks->format_pc(pcstr, sizeof(pcstr));
    const char *file = site ? strrchr(site, '/') : NULL;
    file = file ? file + 1 : (site ? site : "?");

    // Another thread (an I/O worker) may not touch the sinks, which feed the
    // emulator thread's event ring: stderr only, then
    bool owner = !(s_hooks && s_hooks->on_owner_thread) || s_hooks->on_owner_thread();

    // The banner (console): impossible to miss in a scrolling terminal
    char bstack[1024];
    line_buf_t b = LB_INIT(bstack);
    bstack[0] = '\0';
    lb_append(&b, LOG_ALERT_RULE, sizeof(LOG_ALERT_RULE) - 1);
    lb_appendf(&b, "!!! ALERT: %s\n", msg.p);
    lb_appendf(&b, "!!!   at %s, %s, instr %llu", file, pcstr, instr);
    if (count > 1)
        lb_appendf(&b, " (seen %u times at this site)", count);
    lb_append(&b, "\n", 1);
    lb_append(&b, LOG_ALERT_RULE, sizeof(LOG_ALERT_RULE) - 1);
    if (s_stdout_fn && owner)
        s_stdout_fn(b.p, s_stdout_user);
    else {
        fputs(b.p, stderr);
        fflush(stderr);
    }

    // The Logs view's record
    if (owner) {
        char lstack[768];
        line_buf_t l = LB_INIT(lstack);
        lstack[0] = '\0';
        lb_appendf(&l, "ALERT: %s (at %s, %s, instr %llu", msg.p, file, pcstr, instr);
        if (count > 1)
            lb_appendf(&l, ", seen %u times", count);
        lb_append(&l, ")", 1);
        emit_ungated(&alert_site, l.p, l.len);
        lb_free(&l);
    }
    lb_free(&b);
    lb_free(&msg);
}

// Emits a status line: plain text to the console and a record to the Logs view.
void log_status(const char *fmt, ...) {
    static log_site_t status_site = {__FILE__, __LINE__, "status", 0, 0};
    char stack[768];
    line_buf_t b = LB_INIT(stack);
    stack[0] = '\0';
    va_list ap;
    va_start(ap, fmt);
    bool ok = lb_vappendf(&b, fmt ? fmt : "", ap);
    va_end(ap);
    if (ok) {
        bool owner = !(s_hooks && s_hooks->on_owner_thread) || s_hooks->on_owner_thread();
        if (owner)
            emit_ungated(&status_site, b.p, b.len);
        lb_append(&b, "\n", 1);
        // Off the emulator thread only stdout is safe (as for alerts)
        if (s_stdout_fn && owner)
            s_stdout_fn(b.p, s_stdout_user);
        else {
            fputs(b.p, stdout);
            fflush(stdout);
        }
    }
    lb_free(&b);
}
