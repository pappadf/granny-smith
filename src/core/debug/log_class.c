// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// log_class.c
// The root `log` node: logging configuration as objects.
//
//   log.set(class=|role=|path=, level=, stdout=, file=, format=, ts=, pc=)
//   log.filter(path)          limit the classes under `path` to its records
//   log.levels([all])         the gates with a setting or a level above 0
//   log.events                every declared event type and its fields
//
// Levels belong to gates, one per class (log.h).  They are set by class name
// or by role tag -- the vocabulary `find` uses -- so a setting can be made
// before a machine exists and survives its replacement.  A path names
// objects that exist now: `log.set path=P` expands, once, into class settings
// for every class with a gate under P.  A process singleton, created at
// shell init.

#include "core_singletons.h" // log_class_init
#include "log.h"
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "value.h"
#include "watch.h"
#include "event/event.h"

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct object *g_log_object = NULL;

// === Helpers ===================================================================

// A string argument, or NULL when absent or empty
static const char *arg_str(const value_t *v) {
    return (v->kind == VK_STRING && v->s && v->s[0]) ? v->s : NULL;
}

// A boolean argument as -1 (absent) / 0 / 1
static int arg_tri(const value_t *v) {
    return v->kind == VK_BOOL ? (v->b ? 1 : 0) : -1;
}

// Resolves `path` to an object of the live tree, or NULL.  An indexed path
// (machine.scsi.bus.device[0], machine.debug.logpoints[0]) resolves to a
// collection member: its value is the entry object.
static struct object *resolve_object(const char *path) {
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n))
        return NULL;
    if (!n.member)
        return n.obj;
    if (n.member->kind == MK_METHOD)
        return NULL;
    value_t v = node_get(n);
    struct object *o = v.kind == VK_OBJECT ? v.obj : NULL;
    value_free(&v);
    return o;
}

// The classes with a gate under a subtree, collected by object_walk
typedef struct {
    const char *names[256];
    int n;
    bool overflow; // a class did not fit
} class_set_t;

static bool collect_class(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    class_set_t *set = ud;
    const class_desc_t *c = object_class(o);
    if (!c || !c->name || !log_gate_for_class(c->name))
        return true;
    for (int i = 0; i < set->n; i++)
        if (strcmp(set->names[i], c->name) == 0)
            return true;
    if (set->n < (int)(sizeof set->names / sizeof set->names[0]))
        set->names[set->n++] = c->name;
    else
        set->overflow = true;
    return true;
}

// The object above `o` in its path: its parent, or the logical parent of a
// collection entry (machine.scsi.bus for machine.scsi.bus.device[0])
static struct object *path_parent(struct object *o) {
    struct object *p = object_parent(o);
    return p ? p : object_logical_parent(o);
}

// The object logging on behalf of `o` when o's own class has no gate: the
// nearest one above it whose class has (the SCSI bus for the bays under it,
// machine.scsi.bus.device[n], whose records name the bay as their source).
// NULL when o logs for itself, or nothing above it does.
static struct object *logging_ancestor(struct object *o) {
    const class_desc_t *own = o ? object_class(o) : NULL;
    if (!o || (own && own->name && log_gate_for_class(own->name)))
        return NULL;
    for (o = path_parent(o); o; o = path_parent(o)) {
        const class_desc_t *c = object_class(o);
        if (c && c->name && log_gate_for_class(c->name))
            return o;
    }
    return NULL;
}

// === log.set ===================================================================

// A growing text: log.set's summary, one line per gate it changed
typedef struct {
    char *p;
    size_t len, cap;
    bool failed; // out of memory: the summary is incomplete
} summary_t;

// Appends formatted text to the summary
static void summary_printf(summary_t *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || t->failed)
        return;
    // Grow to fit the text and its terminator
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap : 256;
        while (cap < t->len + (size_t)n + 1)
            cap *= 2;
        char *p = realloc(t->p, cap);
        if (!p) {
            t->failed = true;
            return;
        }
        t->p = p;
        t->cap = cap;
    }
    va_start(ap, fmt);
    vsnprintf(t->p + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    t->len += (size_t)n;
}

// Appends one gate's resolved settings to the summary, a line each
static void summary_gate(summary_t *t, log_gate_t *g) {
    if (t->len)
        summary_printf(t, "\n");
    summary_printf(t, "%s", g->classes[0] ? g->classes[0] : g->name);
    for (int i = 1; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        summary_printf(t, ",%s", g->classes[i]);
    static const char *const from[] = {"default", "role", "class"};
    summary_printf(t, " role=%s level=%d (%s) stdout=%s file=%s format=%s ts=%s pc=%s", g->role ? g->role : "-",
                   g->level, from[g->origin < 3 ? g->origin : 0], g->to_stdout ? "on" : "off",
                   g->file_path ? g->file_path : "off", g->jsonl ? "jsonl" : "text", g->timestamp ? "on" : "off",
                   g->show_pc ? "on" : "off");
}

// log.set's result: the summary as a string (the caller shows it, the
// terminal by printing it), freed here
static value_t summary_result(summary_t *t) {
    value_t r = t->p && !t->failed ? val_str(t->p) : val_none();
    free(t->p);
    return r;
}

// The role whose gates a summary collects, and the summary
typedef struct {
    const char *role;
    summary_t *t;
} role_summary_t;

// log_foreach_gate callback: summarise the gates whose role matches
static void summary_role_cb(log_gate_t *g, void *ud) {
    role_summary_t *rs = ud;
    if (g->role && strcmp(g->role, rs->role) == 0)
        summary_gate(rs->t, g);
}

// The error for a setting that failed: a file names fopen's reason
static value_t set_error(const char *what, const char *name, const log_setting_t *s) {
    int err = errno; // set on every failure (log.h)
    if (s->file)
        return val_err("log.set: cannot set log file '%s': %s", s->file, strerror(err));
    return val_err("log.set: cannot set %s '%s': %s", what, name, strerror(err));
}

// Applies `s` to every class in `set`; the error, or val_none
static value_t apply_classes(const class_set_t *set, const log_setting_t *s) {
    for (int i = 0; i < set->n; i++)
        if (log_set_class(set->names[i], s) != 0)
            return set_error("class", set->names[i], s);
    return val_none();
}

// `log.set(class=|role=|path=, level=, stdout=, file=, format=, ts=, pc=)`
static DEF_METHOD(log_method_set) {
    const char *cls = arg_str(&argv[0]);
    const char *role = arg_str(&argv[1]);
    const char *path = arg_str(&argv[2]);
    if ((cls != NULL) + (role != NULL) + (path != NULL) != 1)
        return val_err("log.set: give exactly one of class=, role= or path=");

    log_setting_t s = LOG_SETTING_NONE;
    // level: a non-negative integer, or "inherit" to remove the setting's level
    if (argv[3].kind == VK_STRING && argv[3].s) {
        if (strcmp(argv[3].s, "inherit") == 0)
            s.level = LOG_LEVEL_INHERIT;
        else {
            char *end = NULL;
            long v = strtol(argv[3].s, &end, 0);
            if (!*argv[3].s || *end || v < 0 || v > LOG_LEVEL_ALL)
                return val_err("log.set: level must be 0..%d or \"inherit\"", LOG_LEVEL_ALL);
            s.level = (int)v;
        }
    } else if (argv[3].kind != VK_NONE) {
        bool ok = false;
        int64_t v = val_as_i64(&argv[3], &ok);
        if (!ok || v < 0 || v > LOG_LEVEL_ALL)
            return val_err("log.set: level must be 0..%d or \"inherit\"", LOG_LEVEL_ALL);
        s.level = (int)v;
    }
    s.to_stdout = arg_tri(&argv[4]);
    if (argv[5].kind == VK_STRING && argv[5].s)
        s.file = argv[5].s;
    if (argv[6].kind == VK_ENUM && argv[6].enm.table)
        s.jsonl = argv[6].enm.idx == 1;
    s.timestamp = arg_tri(&argv[7]);
    s.show_pc = arg_tri(&argv[8]);

    if (cls) {
        if (!log_gate_for_class(cls))
            return val_err("log.set: no class '%s' logs (log.levels all=true lists them)", cls);
        if (log_set_class(cls, &s) != 0)
            return set_error("class", cls, &s);
        summary_t t = {0};
        summary_gate(&t, log_gate_for_class(cls));
        return summary_result(&t);
    }
    if (role) {
        if (!log_role_known(role))
            return val_err("log.set: no logging class has role '%s'", role);
        if (log_set_role(role, &s) != 0)
            return set_error("role", role, &s);
        summary_t t = {0};
        role_summary_t rs = {role, &t};
        log_foreach_gate(summary_role_cb, &rs);
        return summary_result(&t);
    }
    // path: expanded now into class settings for every class with a gate under it
    struct object *start = resolve_object(path);
    if (!start)
        return val_err("log.set: path '%s' does not resolve", path);
    class_set_t set = {.n = 0};
    const object_visitor_t v = {.object = collect_class};
    object_walk(start, &v, &set);
    // A part that logs through the object above it (a SCSI bay, whose records
    // are its bus's): that object's class
    struct object *up = logging_ancestor(start);
    if (up)
        collect_class(up, NULL, NULL, false, true, &set);
    if (set.n == 0)
        return val_err("log.set: no class under '%s' logs", path);
    // Applying only the classes that fit would silently skip the rest
    if (set.overflow)
        return val_err("log.set: more than %d logging classes under '%s'; set a narrower path",
                       (int)(sizeof set.names / sizeof set.names[0]), path);
    value_t r = apply_classes(&set, &s);
    if (r.kind == VK_ERROR)
        return r;
    summary_t t = {0};
    for (int i = 0; i < set.n; i++)
        summary_gate(&t, log_gate_for_class(set.names[i]));
    return summary_result(&t);
}

static const char *const log_format_values[] = {"text", "jsonl", NULL};

static const arg_decl_t log_set_args[] = {
    {.name = "class",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "A class name, as find matches it"},
    {.name = "role", .kind = VK_STRING, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "A role tag: every class with it"},
    {.name = "path",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "An object path: every class with a gate under it, now"},
    {.name = "level",
     .kind = VK_ANY,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_POLY,
     .doc = "Verbosity (0 errors only; 1 warnings; 2 state; 3 per transaction; 4+ detail), or \"inherit\""},
    {.name = "stdout", .kind = VK_BOOL, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Print to the console"},
    {.name = "file",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Append to this path; \"off\" closes it"},
    {.name = "format",
     .kind = VK_ENUM,
     .enum_values = log_format_values,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "The file's format: text lines or JSON lines"},
    {.name = "ts",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Stamp each line with the instruction count"},
    {.name = "pc", .kind = VK_BOOL, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Stamp each line with the guest PC"},
};

// === log.filter ================================================================

// Marks every object under a subtree, and the gates of their classes
static bool mark_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via, (void)path, (void)basic, (void)first, (void)ud;
    object_set_log_mark(o, log_filter_generation());
    const class_desc_t *c = object_class(o);
    if (c && c->name)
        log_filter_add_gate(log_gate_for_class(c->name));
    return true;
}

// `log.filter(path)` -- limit the classes with an object under `path`, and
// the class logging for it from above (a bay's bus), to records whose source
// is under it; repeatable; no path clears every filter
static DEF_METHOD(log_method_filter) {
    const char *path = argc > 0 ? arg_str(&argv[0]) : NULL;
    if (!path) {
        log_filter_clear(); // a new generation: every mark is void
        out_printf("log filters cleared\n");
        return val_none();
    }
    struct object *start = resolve_object(path);
    if (!start)
        return val_err("log.filter: path '%s' does not resolve", path);
    // Refuse before marking: a filter that is applied but not listed in
    // log.levels would be invisible
    if (log_filter_count() >= LOG_FILTER_MAX)
        return val_err("log.filter: at most %d filter paths; clear them with log.filter()", LOG_FILTER_MAX);
    const object_visitor_t v = {.object = mark_visit};
    object_walk(start, &v, NULL);
    // An object with no class of its own that logs (a SCSI bay): the class
    // logging on its behalf from above (its bus) is limited to it, as its
    // records name the bay as their source
    struct object *up = logging_ancestor(start);
    const class_desc_t *uc = up ? object_class(up) : NULL;
    if (uc)
        log_filter_add_gate(log_gate_for_class(uc->name));
    log_filter_add_path(path);
    return val_none();
}

static const arg_decl_t log_filter_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "A subtree of the running machine; omitted: clear every filter"},
};

// === log.levels ================================================================

// The class names of a gate, as a list
static value_t gate_classes(const log_gate_t *g) {
    value_t *items = NULL;
    size_t n = 0, cap = 0;
    for (int i = 0; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        val_list_push(&items, &n, &cap, val_str(g->classes[i]));
    return val_list(items, n);
}

// The class names of the objects in the tree now, for a gate's `present`
#define LIVE_CLASSES_MAX 512
typedef struct {
    const char *names[LIVE_CLASSES_MAX];
    int n;
    bool overflow; // a class did not fit: `present` would be wrong
} live_classes_t;

// object_walk callback: notes the class of each object, once
static bool live_class_cb(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via;
    (void)path;
    (void)basic;
    live_classes_t *lc = ud;
    const class_desc_t *c = object_class(o);
    if (first && c && c->name) {
        if (lc->n < LIVE_CLASSES_MAX)
            lc->names[lc->n++] = c->name;
        else
            lc->overflow = true;
    }
    return true;
}

// True when an object of one of the gate's classes is in the tree
static bool gate_present(const log_gate_t *g, const live_classes_t *lc) {
    for (int i = 0; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        for (int j = 0; j < lc->n; j++)
            if (strcmp(g->classes[i], lc->names[j]) == 0)
                return true;
    return false;
}

typedef struct {
    value_t *items;
    size_t n, cap;
    bool all;
    const live_classes_t *live;
} levels_acc_t;

// log_foreach_gate callback: one map per gate worth listing
static void levels_cb(log_gate_t *g, void *ud) {
    levels_acc_t *a = ud;
    if (!a->all && g->level == g->default_level && g->origin == LOG_ORIGIN_DEFAULT && !g->file_path)
        return;
    static const char *const from[] = {"default", "role", "class"};
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "gate", val_str(g->name));
    val_map_put(b, "classes", gate_classes(g));
    val_map_put(b, "role", g->role ? val_str(g->role) : val_none());
    val_map_put(b, "level", val_uint(4, (uint64_t)g->level));
    val_map_put(b, "from", val_str(from[g->origin < 3 ? g->origin : 0]));
    val_map_put(b, "stdout", val_bool(g->to_stdout));
    val_map_put(b, "file", val_str(g->file_path ? g->file_path : "off"));
    val_map_put(b, "format", val_str(g->jsonl ? "jsonl" : "text"));
    val_map_put(b, "ts", val_bool(g->timestamp));
    val_map_put(b, "pc", val_bool(g->show_pc));
    val_map_put(b, "filtered", val_bool(g->filtered));
    val_map_put(b, "present", val_bool(gate_present(g, a->live)));
    val_list_push(&a->items, &a->n, &a->cap, val_map_finish(b));
}

typedef struct {
    value_t *items;
    size_t n, cap;
} roles_acc_t;

// log_foreach_setting callback: one {role, level} per role setting
static void role_setting_cb(const log_setting_view_t *s, void *ud) {
    roles_acc_t *a = ud;
    if (!s->is_role)
        return;
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "role", val_str(s->key));
    val_map_put(b, "level", s->level < 0 ? val_none() : val_uint(4, (uint64_t)s->level));
    val_map_put(b, "stdout", s->to_stdout < 0 ? val_none() : val_bool(s->to_stdout != 0));
    val_list_push(&a->items, &a->n, &a->cap, val_map_finish(b));
}

// `log.levels([all])` -- {gates: [...], roles: [...], filters: [...]}
static DEF_METHOD(log_method_levels) {
    static live_classes_t live;
    live.n = 0;
    live.overflow = false;
    object_visitor_t v = {.object = live_class_cb};
    object_walk(object_root(), &v, &live);
    if (live.overflow)
        return val_err("log.levels: more than %d classes in the tree", LIVE_CLASSES_MAX);
    levels_acc_t a = {.all = argc > 0 && argv[0].kind == VK_BOOL && argv[0].b, .live = &live};
    log_foreach_gate(levels_cb, &a);
    roles_acc_t ra = {0};
    log_foreach_setting(role_setting_cb, &ra);
    value_t *fl = NULL;
    size_t fn = 0, fc = 0;
    for (int i = 0; i < log_filter_count(); i++)
        val_list_push(&fl, &fn, &fc, val_str(log_filter_path(i)));
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "gates", val_list(a.items, a.n));
    val_map_put(b, "roles", val_list(ra.items, ra.n));
    val_map_put(b, "filters", val_list(fl, fn));
    return val_map_finish(b);
}

static const arg_decl_t log_levels_args[] = {
    {.name = "all",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "List every gate, not only the set ones"},
};

// === log.events ================================================================

static const char *const k_kind_names[] = {"instant", "begin", "end", "state", "counter"};
static const char *const k_ftype_names[] = {"u32", "i32", "u64", "i64", "f64", "bool", "enum", "str", "bytes"};

// The kind's name
static const char *kind_name(int k) {
    return (k >= 0 && k < 5) ? k_kind_names[k] : "instant";
}

typedef struct {
    value_t *items;
    size_t n, cap;
} list_acc_t;

// One map for event `ev` as class `cls` declares it
static value_t event_map(const log_event_t *ev, const char *cls) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "class", val_str(cls));
    // A shared gate's classes are set together (log.set class= sets them all)
    val_map_put(b, "gate", val_str(ev->gate->name));
    if (ev->gate->classes[0] && ev->gate->classes[1])
        val_map_put(b, "shared", gate_classes(ev->gate));
    val_map_put(b, "name", val_str(ev->name));
    val_map_put(b, "level", val_uint(4, (uint64_t)ev->level));
    val_map_put(b, "kind", val_str(kind_name(ev->kind)));
    val_map_put(b, "template", val_str(ev->tmpl ? ev->tmpl : ""));
    if (ev->value)
        val_map_put(b, "value", val_str(ev->value));
    if (ev->duration)
        val_map_put(b, "duration", val_str(ev->duration));
    if (ev->from)
        val_map_put(b, "from", val_str(ev->from));
    if (ev->to)
        val_map_put(b, "to", val_str(ev->to));
    if (ev->doc)
        val_map_put(b, "doc", val_str(ev->doc));
    value_t *fields = NULL;
    size_t fn = 0, fc = 0;
    for (int i = 0; i < ev->nfields; i++) {
        const log_field_t *f = &ev->fields[i];
        value_map_builder_t *fb = val_map_new();
        val_map_put(fb, "name", val_str(f->name));
        val_map_put(fb, "type", val_str(f->type < 9 ? k_ftype_names[f->type] : "?"));
        if (f->flags & LOG_FF_HEX)
            val_map_put(fb, "hex", val_bool(true));
        if (f->names) {
            value_t *names = NULL;
            size_t nn = 0, nc = 0;
            for (int k = 0; f->names[k]; k++)
                val_list_push(&names, &nn, &nc, val_str(f->names[k]));
            val_map_put(fb, "values", val_list(names, nn));
        }
        val_list_push(&fields, &fn, &fc, val_map_finish(fb));
    }
    val_map_put(b, "fields", val_list(fields, fn));
    return val_map_finish(b);
}

// log_foreach_event callback: one map per declared event and class -- an
// event of a shared gate (the PowerPC's ppc601/ppc604/ppc750) is listed
// under each class, as its records name the class of their source
static void events_cb(const log_event_t *ev, void *ud) {
    list_acc_t *a = ud;
    const log_gate_t *g = ev->gate;
    if (!g->classes[0]) {
        val_list_push(&a->items, &a->n, &a->cap, event_map(ev, log_gate_class(g)));
        return;
    }
    for (int i = 0; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        val_list_push(&a->items, &a->n, &a->cap, event_map(ev, g->classes[i]));
}

// `log.events` -- every declared event type, with its class, kind and fields
static DEF_GETTER(log_attr_events) {
    list_acc_t a = {0};
    log_foreach_event(events_cb, &a);
    return val_list(a.items, a.n);
}

// `log.classes` -- every class that has a gate, by name (for pickers)
static void classes_cb(log_gate_t *g, void *ud) {
    list_acc_t *a = ud;
    for (int i = 0; i < LOG_GATE_MAX_CLASSES && g->classes[i]; i++)
        val_list_push(&a->items, &a->n, &a->cap, val_str(g->classes[i]));
}

static DEF_GETTER(log_attr_classes) {
    list_acc_t a = {0};
    log_foreach_gate(classes_cb, &a);
    return val_list(a.items, a.n);
}

// `log.roles` -- every role a gate carries
static void roles_cb(log_gate_t *g, void *ud) {
    list_acc_t *a = ud;
    if (!g->role)
        return;
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->items[i].s, g->role) == 0)
            return;
    val_list_push(&a->items, &a->n, &a->cap, val_str(g->role));
}

static DEF_GETTER(log_attr_roles) {
    list_acc_t a = {0};
    log_foreach_gate(roles_cb, &a);
    return val_list(a.items, a.n);
}

// `log.epoch` -- the current record epoch (one per machine replacement)
static DEF_GETTER(log_attr_epoch) {
    return val_uint(4, log_epoch());
}

// === Status lines ===================================================================

// `log.status_every` — seconds between two status lines on the console
// (watch.h); 0, the default, turns the line off.
static DEF_GETTER(log_attr_status_every_get) {
    return val_uint(4, watch_get_interval());
}

static DEF_SETTER(log_attr_status_every_set) {
    bool ok = false;
    int64_t secs = val_as_i64(&in, &ok);
    value_free(&in);
    if (!ok || secs < 0 || secs > 86400)
        return val_err("status_every is a number of seconds, 0 to 86400 (0: off)");
    watch_set_interval((uint32_t)secs);
    return val_none();
}

// `log.perf_every` — seconds between two perf lines on the console
// (watch.h); 0 (the default) turns them off.  The page runs its own
// monitor at the same interval (its lines start "page:"), so it is told.
static DEF_GETTER(log_attr_perf_every_get) {
    return val_uint(4, watch_get_perf_interval());
}

static DEF_SETTER(log_attr_perf_every_set) {
    bool ok = false;
    int64_t secs = val_as_i64(&in, &ok);
    value_free(&in);
    if (!ok || secs < 0 || secs > 3600)
        return val_err("perf_every is a number of seconds, 0 to 3600 (0: off)");
    watch_set_perf_interval((uint32_t)secs);
    event_emitf(GS_EVENT_STATE, "{\"event\":\"perf_every\",\"seconds\":%u}", (unsigned)secs);
    return val_none();
}

// `log.alerts` — how many alerts (LOG_ALERT) have been raised since start
static DEF_GETTER(log_attr_alerts) {
    return val_uint(8, log_alert_total());
}

// `log.status()` — print the status line now
static DEF_METHOD(log_method_status) {
    watch_report_now();
    return val_none();
}

// `log.reset()` — every class and role back to its default, filters cleared
static DEF_METHOD(log_method_reset) {
    log_reset_settings();
    return val_none();
}

static const member_t log_members[] = {
    {.kind = MK_METHOD,
     .name = "set",
     .examples = EXAMPLES("log.set class=scsi_bus level=3", "log.set path=machine.scsi level=4 stdout=false",
     "log.set role=scsi_controller level=3 file=/opfs/upload/scsi.jsonl format=jsonl", "log.set class=scsi_bus level=inherit file=off"),
     .doc = "Set the level and sinks of a class, a role, or every class under a path: log.set(class=|role=|path=, "
            "level=, stdout=, file=, format=, ts=, pc=)", .method = {.ui_flags = MM_MUTATE, METHOD_ARGS(log_set_args), .result = VK_STRING, .fn = log_method_set}},
    {.kind = MK_METHOD,
     .name = "filter",
     .examples = EXAMPLES("log.filter machine.scsi.bus.device[0]", "log.filter"),
     .doc = "Limit the classes under a path to records from that subtree (repeatable); no path clears",
     .method = {.ui_flags = MM_MUTATE, METHOD_ARGS(log_filter_args), .result = VK_NONE, .fn = log_method_filter}},
    {.kind = MK_METHOD,
     .name = "reset",
     .doc = "Every class and role back to its default level and sinks, and the filters cleared (log.set's and "
            "log.filter's work undone)", .method = {.ui_flags = MM_MUTATE, .args = NULL, .nargs = 0, .result = VK_NONE, .fn = log_method_reset}},
    {.kind = MK_METHOD,
     .name = "levels",
     .doc = "The gates with a setting or a level above 0 (all=true: every gate; present: the running machine has one), "
            "the role settings, and the active filters", .method = {METHOD_ARGS(log_levels_args), .result = VK_MAP, .fn = log_method_levels}},
    {.kind = MK_ATTR,
     .name = "events",
     .doc = "Every declared log event type: class, name, level, kind, template and typed fields",
     .attr = {.type = VK_LIST, .get = log_attr_events}},
    {.kind = MK_ATTR,
     .name = "classes",
     .doc = "Every class that logs (has a gate), by name",
     .attr = {.type = VK_LIST, .get = log_attr_classes}},
    {.kind = MK_ATTR,
     .name = "roles",
     .doc = "Every role tag a logging class carries",
     .attr = {.type = VK_LIST, .get = log_attr_roles}},
    {.kind = MK_ATTR,
     .name = "epoch",
     .doc = "The record epoch: 1 at start, one more at each machine replacement",
     .attr = {.type = VK_UINT, .width = 4, .get = log_attr_epoch}},
    {.kind = MK_ATTR,
     .name = "status_every",
     .doc = "Seconds between two status lines on the console (what the machine is doing); 0 (default): off",
     .attr = {.type = VK_UINT, .width = 4, .get = log_attr_status_every_get, .set = log_attr_status_every_set}},
    {.kind = MK_ATTR,
     .name = "perf_every",
     .doc = "Seconds between two perf lines on the console (MIPS, ticks, scheduler, JIT, GPU waits); 0: off",
     .attr = {.type = VK_UINT, .width = 4, .get = log_attr_perf_every_get, .set = log_attr_perf_every_set}},
    {.kind = MK_ATTR,
     .name = "alerts",
     .doc = "Alerts raised since start (disk errors, failed checkpoints, a hung guest...)",
     .attr = {.type = VK_UINT, .width = 8, .get = log_attr_alerts}},
    {.kind = MK_METHOD,
     .name = "status",
     .doc = "Print the status line now: run state, PC, MIPS, disk traffic, the Mac OS's Ticks and app, the screen",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = log_method_status}},
};

static const class_desc_t log_class = {
    .name = "log",
    .members = log_members,
    .n_members = sizeof(log_members) / sizeof(log_members[0]),
    .doc = "Logging configuration: levels and sinks by class and role, instance filters, declared events",
};

void log_class_init(void) {
    if (g_log_object)
        return;
    g_log_object = object_new(&log_class, NULL, "log");
    if (!g_log_object)
        return;
    object_set_label(g_log_object, "Logs");
    object_set_order(g_log_object, OBJ_ORDER_LOG);
    object_attach(object_root(), g_log_object);
}
