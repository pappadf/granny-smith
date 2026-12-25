// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// shell.c
// Interactive command shell for emulator debugging and control.

#include "shell.h"
#include "out.h"

#include "shell_internal.h"
#include "value_format.h"

#include "alias.h"
#include "cmd_complete.h"
#include "commands.h"
#include "debug.h"
#include "gs_lua.h"
#include "log.h"
#include "meta.h"
#include "object.h"
#include "parse.h"
#include "report.h"
#include "system.h"
#include "usage.h"
#include "value.h"
#include "job/job.h"

#include <inttypes.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

// Makes shell_init idempotent.  Read and written only by shell_init, on the
// emulator thread (core_init), so a plain flag.
static bool shell_initialized = false;

// === Value printing (the REPL formatting surface) ==========================

// What the REPL prints in place of a VFLAG_SENSITIVE value
#define SHELL_SENSITIVE_TEXT "<sensitive>"

// Print one scalar value inline (no trailing newline). Used as the
// rhs in the object-attribute table dump and inside list expansion.
// Mirrors the per-kind formatting in format_value_print but without
// a trailing newline so it composes into a `name = value` line.
static void format_scalar_inline(const value_t *v) {
    if (!v)
        return;
    // A sensitive value (VFLAG_SENSITIVE: a password, a key) never prints
    if (v->flags & VFLAG_SENSITIVE) {
        out_puts(SHELL_SENSITIVE_TEXT);
        return;
    }
    vbuf_t b = {0};
    value_format(v, VFMT_INLINE, &b);
    if (b.p)
        out_puts(b.p);
    vbuf_free(&b);
}

// Widest name column the REPL tables pad to; longer names are cut to fit
#define NAME_COL_MAX 24

// Print `name` left-aligned in a column of `width` display cells (width is
// at most NAME_COL_MAX).  A name longer than the column is cut and ends in
// an ellipsis, so the separator after it stays in line with the others.
static void print_name_cell(const char *name, int width) {
    int len = (int)strlen(name);
    if (len <= width)
        out_printf("%-*s", width, name);
    else
        out_printf("%.*s\u2026", width - 1, name); // one ellipsis cell keeps the column
}

// Print an object as a multi-line `name = value` table. Walks the
// class's member table and reads each attribute through its getter;
// child objects show as `<class:name>` placeholders (drill in via
// the path to see their state); methods are skipped.
static void format_object_table(struct object *o) {
    if (!o)
        return;
    const class_desc_t *cls = object_class(o);
    if (!cls || !cls->members || cls->n_members == 0) {
        const char *cls_name = (cls && cls->name) ? cls->name : "object";
        const char *o_name = object_name(o);
        out_printf("<%s:%s>\n", cls_name, o_name ? o_name : "");
        return;
    }
    // Pass 1: compute the longest member name so we can right-pad.
    int width = 0;
    for (size_t i = 0; i < cls->n_members; i++) {
        const member_t *mb = &cls->members[i];
        if (!mb->name)
            continue;
        if (mb->kind == MK_METHOD)
            continue;
        int len = (int)strlen(mb->name);
        if (len > width)
            width = len;
    }
    if (width > NAME_COL_MAX)
        width = NAME_COL_MAX; // cap so very long attr names don't blow the layout
    // Pass 2: print attrs first, then children.
    for (size_t i = 0; i < cls->n_members; i++) {
        const member_t *mb = &cls->members[i];
        if (!mb->name)
            continue;
        if (mb->kind != MK_ATTR)
            continue;
        if (!mb->attr.get)
            continue;
        value_t v = object_attr_get(o, mb);
        print_name_cell(mb->name, width);
        out_puts(" = ");
        format_scalar_inline(&v);
        out_printf("\n");
        value_free(&v);
    }
    for (size_t i = 0; i < cls->n_members; i++) {
        const member_t *mb = &cls->members[i];
        if (!mb->name || mb->kind != MK_CHILD)
            continue;
        const class_desc_t *ccls = mb->child.collection ? mb->child.collection->entry : mb->child.cls;
        const char *child_cls = (ccls && ccls->name) ? ccls->name : "object";
        print_name_cell(mb->name, width);
        out_printf(" : <%s%s>\n", child_cls, mb->child.collection ? "[]" : "");
    }
}

// Render one cell of the object-list table into buf. Scalar kinds only;
// structured kinds render as compact placeholders.
static void format_cell(const value_t *v, char *buf, size_t buf_size) {
    if (v->flags & VFLAG_SENSITIVE) {
        snprintf(buf, buf_size, "%s", SHELL_SENSITIVE_TEXT);
        return;
    }
    value_format_into(v, VFMT_CELL, buf, buf_size);
}

#define TABLE_MAX_COLS 12
#define TABLE_CELL_MAX 48

// A VK_LIST whose elements are all objects of one class prints as a
// table — columns from the class's attributes. This is what lets
// `debug.breakpoints.entries` at the prompt render the same table the
// retired `list` methods used to print. Returns false when the list
// isn't table-shaped (caller falls back to inline list rendering).
static bool try_print_object_table(const value_t *v) {
    if (v->kind != VK_LIST || v->list.len == 0)
        return false;
    const class_desc_t *cls = NULL;
    for (size_t i = 0; i < v->list.len; i++) {
        const value_t *e = &v->list.items[i];
        if (e->kind != VK_OBJECT || !e->obj)
            return false;
        const class_desc_t *c = object_class(e->obj);
        if (!c || (cls && c != cls))
            return false;
        cls = c;
    }
    if (!cls || !cls->members)
        return false;
    // Collect attribute columns.
    int cols[TABLE_MAX_COLS];
    int n_cols = 0;
    for (size_t i = 0; i < cls->n_members && n_cols < TABLE_MAX_COLS; i++) {
        const member_t *mb = &cls->members[i];
        if (mb->kind == MK_ATTR && mb->name && mb->attr.get)
            cols[n_cols++] = (int)i;
    }
    if (n_cols == 0)
        return false;
    // Format every cell once (a getter may be costly, or not idempotent),
    // measuring the columns as it goes; then print.
    size_t n_cells = v->list.len * (size_t)n_cols;
    char(*cells)[TABLE_CELL_MAX] = calloc(n_cells, TABLE_CELL_MAX);
    if (!cells)
        return false; // the caller's inline list rendering needs no buffer
    int width[TABLE_MAX_COLS];
    for (int c = 0; c < n_cols; c++)
        width[c] = (int)strlen(cls->members[cols[c]].name);
    for (size_t i = 0; i < v->list.len; i++) {
        for (int c = 0; c < n_cols; c++) {
            const member_t *mb = &cls->members[cols[c]];
            char *cell = cells[i * (size_t)n_cols + (size_t)c];
            value_t cv = object_attr_get(v->list.items[i].obj, mb);
            format_cell(&cv, cell, TABLE_CELL_MAX);
            value_free(&cv);
            int len = (int)strlen(cell);
            if (len > width[c])
                width[c] = len;
        }
    }
    // Header + rows.
    for (int c = 0; c < n_cols; c++)
        out_printf("%-*s%s", width[c], cls->members[cols[c]].name, c + 1 < n_cols ? "  " : "\n");
    for (size_t i = 0; i < v->list.len; i++)
        for (int c = 0; c < n_cols; c++)
            out_printf("%-*s%s", width[c], cells[i * (size_t)n_cols + (size_t)c], c + 1 < n_cols ? "  " : "\n");
    free(cells);
    return true;
}

// A VK_LIST whose elements are all maps with the same keys, in the same
// order (`files.list`: name, type, size, ...), prints as a table: the keys
// are the columns.  Returns false when the list isn't table-shaped.
static bool try_print_map_table(const value_t *v) {
    if (v->kind != VK_LIST || v->list.len == 0)
        return false;
    const value_t *first = &v->list.items[0];
    if (first->kind != VK_MAP || first->map.len == 0 || first->map.len > TABLE_MAX_COLS)
        return false;
    size_t n_cols = first->map.len;
    for (size_t i = 0; i < v->list.len; i++) {
        const value_t *e = &v->list.items[i];
        if (e->kind != VK_MAP || e->map.len != n_cols)
            return false;
        for (size_t c = 0; c < n_cols; c++) {
            const char *k = e->map.entries[c].key, *k0 = first->map.entries[c].key;
            if (!k || !k0 || strcmp(k, k0) != 0)
                return false;
        }
    }
    int width[TABLE_MAX_COLS];
    char cell[TABLE_CELL_MAX];
    for (size_t c = 0; c < n_cols; c++)
        width[c] = (int)strlen(first->map.entries[c].key);
    for (size_t i = 0; i < v->list.len; i++) {
        for (size_t c = 0; c < n_cols; c++) {
            format_cell(&v->list.items[i].map.entries[c].val, cell, sizeof(cell));
            int len = (int)strlen(cell);
            if (len > width[c])
                width[c] = len;
        }
    }
    // The last column is not padded: no trailing blanks.
    for (size_t c = 0; c < n_cols; c++)
        out_printf("%-*s%s", c + 1 < n_cols ? width[c] : 0, first->map.entries[c].key, c + 1 < n_cols ? "  " : "\n");
    for (size_t i = 0; i < v->list.len; i++) {
        for (size_t c = 0; c < n_cols; c++) {
            format_cell(&v->list.items[i].map.entries[c].val, cell, sizeof(cell));
            out_printf("%-*s%s", c + 1 < n_cols ? width[c] : 0, cell, c + 1 < n_cols ? "  " : "\n");
        }
    }
    return true;
}

// Top-level REPL result printing.
//
// The per-kind rendering is value_format's; what stays here is the
// PRESENTATION this surface adds and no other does: a list of same-class
// objects becomes an attribute table, a map becomes aligned `key : value`
// rows, and a bare object becomes its attribute table.  Those are layout
// decisions about a terminal, not renderings of a value.  A list of maps
// with the same keys becomes a table too.
//
// Scalars render in VFMT_REPL, which differs from the VFMT_TEXT that `${x}`
// uses in exactly one respect: VK_BYTES carries its `0x` and is never capped,
// because asking for the value alone is asking for all of it.
static void format_value_print(const value_t *v) {
    if (!v)
        return;
    switch (v->kind) {
    case VK_NONE:
        break;

    case VK_LIST: {
        // A list of same-class objects renders as an attribute table.
        if (try_print_object_table(v))
            break;
        // A list of maps with the same keys renders as a table of them.
        if (try_print_map_table(v))
            break;
        out_putc('[');
        for (size_t i = 0; i < v->list.len; i++) {
            if (i)
                out_puts(", ");
            // Elements compose into one line, so they render quoted and
            // capped -- VFMT_INLINE, not the mode the container used.
            format_scalar_inline(&v->list.items[i]);
        }
        out_puts("]\n");
        break;
    }

    case VK_MAP: {
        // Aligned `key : value` rows; nested maps/lists show as compact
        // placeholders (drill in via map.key / map[i]).
        int width = 0;
        for (size_t i = 0; i < v->map.len; i++) {
            const char *k = v->map.entries[i].key;
            int klen = k ? (int)strlen(k) : 0;
            if (klen > width)
                width = klen;
        }
        if (width > NAME_COL_MAX)
            width = NAME_COL_MAX; // cap so very long keys don't blow the layout
        for (size_t i = 0; i < v->map.len; i++) {
            print_name_cell(v->map.entries[i].key ? v->map.entries[i].key : "", width);
            out_puts(" : ");
            format_scalar_inline(&v->map.entries[i].val);
            out_putc('\n');
        }
        break;
    }

    case VK_OBJECT:
        // Bare-read of an object prints its attributes as a `name = value`
        // table. Methods are skipped; child nodes show as placeholders.
        format_object_table(v->obj);
        break;

    case VK_ERROR:
        // The one kind that goes to stderr: results are stdout, diagnostics
        // are stderr, and a script's captured output depends on the split.
        fprintf(stderr, "%s\n", v->err ? v->err : "(error)");
        break;

    default: {
        if (v->flags & VFLAG_SENSITIVE) {
            out_puts(SHELL_SENSITIVE_TEXT "\n");
            break;
        }
        vbuf_t b = {0};
        value_format(v, VFMT_REPL, &b);
        if (b.p)
            out_puts(b.p);
        out_putc('\n');
        vbuf_free(&b);
        break;
    }
    }
}

// Public print surface for the terminal's results (gs_lua.c's command
// form).  Printing reads attributes (an object renders as its attribute
// table); everything that prints runs on the emulator thread.
//
// Inside a job the printed text is bracketed by annotation records: a
// `value_begin` before it and a `value` after it carrying the value as
// tagged JSON, so a console can render the text between them as one
// structured entry.  The text itself does not change.
void shell_print_value(const value_t *v) {
    bool annotate = v && v->kind != VK_NONE && v->kind != VK_ERROR;
    if (annotate)
        annotate = job_annotate("value_begin", NULL, NULL, NULL);
    format_value_print(v);
    if (!annotate)
        return;
    // {json: V}, or {truncated: true} when that does not fit a record.
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "json", value_dup(v));
    value_t full = val_map_finish(b);
    b = val_map_new();
    val_map_put(b, "truncated", val_bool(true));
    value_t reduced = val_map_finish(b);
    job_annotate("value", &full, &reduced, NULL);
    value_free(&full);
    value_free(&reduced);
}

// Compose the current shell prompt.  Short and state-aware:
//   no machine       -> "gs> "
//   machine running  -> "gs <model>> "         (a sampled PC would be stale)
//   machine stopped  -> "gs <model> @<pc>> "   (where execution halted)
// Centralised here so the Shell class's `prompt` attribute, the headless
// REPL's `print_prompt`, and any future consumer share a single source
// of truth.
void shell_build_prompt(char *buf, size_t buf_size) {
    if (!buf || buf_size == 0)
        return;
    buf[0] = '\0';
    const char *model = system_machine_model_id();
    if (!model) {
        snprintf(buf, buf_size, "gs> ");
        return;
    }
    scheduler_t *sched = system_scheduler();
    // The main CPU through the debug interface: the 68K or the PowerPC
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if ((sched && scheduler_is_running(sched)) || !dif)
        snprintf(buf, buf_size, "gs %s> ", model);
    else
        snprintf(buf, buf_size, "gs %s @%08X> ", model, dif->get_pc(dif->ctx));
}

// Provider wired into the Meta class so `meta.complete(line, cursor)`
// runs the shell's full tab-completion engine. The Meta layer treats a
// missing provider as "completion service not available" (empty list);
// shell_init registers this wrapper so the bridge has the engine wired
// once the worker is ready.
static value_t shell_meta_complete_provider(const char *line, int cursor) {
    struct completion comp;
    memset(&comp, 0, sizeof(comp));
    shell_complete(line ? line : "", cursor, &comp);
    if (comp.count <= 0) {
        completion_free(&comp);
        return val_list(NULL, 0);
    }
    value_t *items = (value_t *)calloc((size_t)comp.count, sizeof(value_t));
    if (!items) {
        completion_free(&comp);
        return val_err("meta.complete: out of memory");
    }
    for (int i = 0; i < comp.count; i++)
        items[i] = val_str(comp.items[i] ? comp.items[i] : "");
    int n = comp.count;
    completion_free(&comp); // the strings were copied by val_str
    return val_list(items, (size_t)n);
}

// The usage layer's reading of a word that is no path: a command.
static usage_word_t usage_word(const char *word, char *target, size_t target_size) {
    return shell_command_lookup(word, NULL, target, target_size) ? USAGE_WORD_COMMAND : USAGE_WORD_NONE;
}

/* --- shell init ---------------------------------------------------------- */
// The shell's own setup: the script engine's reporter and the completion
// provider.
// Process bootstrap (logging, the job layer, the object root and its
// singletons) is core_init's (core_init.c), which calls this.
int shell_init(void) {
    if (shell_initialized)
        return 0;

    // A failed script reports to its job's stream (report.h).
    gs_lua_set_reporter(script_report_error);

    // Wire the Meta class's `complete(line, cursor)` method to the
    // shell's tab-completion engine.
    meta_complete_register(shell_meta_complete_provider);
    object_usage_set_word_resolver(usage_word);

    shell_initialized = true;
    return 0;
}
