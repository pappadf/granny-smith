// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// shell_class.c
// The `shell` class on the object root — the last subsystem to enter
// the object model. After this lands, the JS bridge's free-form-line
// kind (pending=4) retires; every JS→C call rides on `object_eval` (kind=1),
// either against typed paths (`cpu.pc`) or against the shell's own
// methods (`shell.run`, `shell.complete`, `shell.expand`, …).
//
// The Shell class is a thin wrapper. Its method bodies forward to the
// script engine (gs_lua.h: a terminal line, a Lua chunk or file, a
// template), `shell_complete`, `shell_highlight` and the alias table. No
// business logic moves here.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alias.h" // shell_alias_class
#include "cmd_complete.h"
#include "gs_lua.h"
#include "highlight.h"
#include "lint.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "shell.h"
#include "usage.h"
#include "value_format.h"
#include "event/event.h"
#include "job/job.h"
#include "mailbox/mailbox.h" // GS_MBX_RESULT_MAX

#include "commands.h"
#include "root.h"
#include "system.h"
#include "value.h"
#include "value_format.h"

// === Attribute getters ====================================================

// `shell.prompt` — current prompt text. Read once per terminal redraw.
static DEF_GETTER(shell_get_prompt) {
    char buf[256];
    shell_build_prompt(buf, sizeof(buf));
    return val_str(buf);
}

// `shell.running` — true while the scheduler is running. The intent is
// "true while a command is in flight"; in practice the
// only commands that meaningfully run are scheduler-driven (the rest
// finish synchronously), so this is the right proxy.
static DEF_GETTER(shell_get_running) {
    scheduler_t *s = system_scheduler();
    return val_bool(s ? scheduler_is_running(s) : false);
}

// `shell.vars`: the `vars` table a script reads (--var), as 'name=value'.
static DEF_GETTER(shell_get_vars) {
    return gs_lua_vars();
}

// === Method bodies ========================================================

// `shell.run(line)` — run one terminal line (a command line or a Lua
// chunk). The return value is the new prompt text, or a VK_ERROR when the
// line failed (the failure has been reported).
//
// Asked for by a client's request, this and the other methods that run a
// script (script_run, eval, lua) queue it as a job and answer when it has
// ended, so a `machine.scheduler.run(N)` in it runs N instructions before the
// next statement on every platform (job_defer_request). Called by a script,
// they run it on the calling stack. Programmatic callers should prefer typed
// `object_eval(path, args)` — this method is for the line-input front-end.
static DEF_METHOD(shell_method_run) {
    if (argc < 1 || argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("shell.run: expected (line)");

    // Strip trailing CR/LF.
    char *line = strdup(argv[0].s);
    if (!line)
        return val_err("shell.run: out of memory");
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
    if (job_defer_request(JOB_FORM_LINE, line, "command failed")) {
        free(line);
        return val_none(); // the job answers
    }

    // The terminal's semantics (gs.shell_line): results and errors print.
    int rc = gs_lua_run_line(line);
    free(line);
    if (rc != 0)
        return val_err("command failed");

    char prompt[256];
    shell_build_prompt(prompt, sizeof(prompt));
    return val_str(prompt);
}

// The JSON the candidate list of one shell.complete result may take: the
// mailbox result limit less room for the span, context and truncated keys
// (the context method path is under 256 characters, 6x when escaped).
#define SHELL_COMPLETE_JSON_BUDGET (GS_MBX_RESULT_MAX - (4u << 10))

// `shell.complete(line, cursor)` — line-level tab completion. Returns
// {candidates: VK_LIST<VK_STRING>, span: {start, end}, truncated} where span
// is the half-open range of line text each candidate replaces (object-path
// candidates cover the whole word; filesystem candidates only the
// basename) and truncated says candidates were dropped (the bound, or a
// list too big for one mailbox result, which keeps its leading candidates).  With detail,
// candidates are {text, kind, doc} and the map adds `context`.  It is the
// one object-model surface of the completion engine.
static DEF_METHOD(shell_method_complete) {
    const char *line = (argc >= 1 && argv[0].kind == VK_STRING && argv[0].s) ? argv[0].s : "";
    int cursor = (int)strlen(line);
    if (argc >= 2) {
        if (argv[1].kind == VK_INT)
            cursor = (int)argv[1].i;
        else if (argv[1].kind == VK_UINT)
            cursor = (int)argv[1].u;
    }
    bool detail = argc >= 3 && argv[2].kind == VK_BOOL && argv[2].b;
    struct completion comp;
    memset(&comp, 0, sizeof(comp));
    shell_complete(line, cursor, &comp);
    value_t *items = NULL;
    int n_items = 0; // candidates that fit the result budget
    if (comp.count > 0) {
        items = (value_t *)calloc((size_t)comp.count, sizeof(value_t));
        if (!items) {
            completion_free(&comp);
            return val_err("shell.complete: out of memory");
        }
        size_t json_used = 0; // JSON bytes the kept candidates render to
        vbuf_t probe = {0};
        for (int i = 0; i < comp.count; i++) {
            const char *text = comp.items[i] ? comp.items[i] : "";
            value_t item;
            if (!detail) {
                item = val_str(text);
            } else {
                // Detail: {text, kind, doc} per candidate.
                value_map_builder_t *c = val_map_new();
                val_map_put(c, "text", val_str(text));
                val_map_put(c, "kind", val_str(comp_kind_name((comp_kind_t)comp.kinds[i])));
                val_map_put(c, "doc", val_str(comp.docs[i] ? comp.docs[i] : ""));
                item = val_map_finish(c);
            }
            // A list too big for the mailbox would come back as an error
            // document instead of candidates: stop at the budget and say
            // `truncated`, so the caller still gets the leading candidates.
            probe.len = 0;
            value_format(&item, VFMT_JSON_TAGGED, &probe);
            json_used += probe.len + 1; // the item plus its separating comma
            if (json_used > SHELL_COMPLETE_JSON_BUDGET) {
                value_free(&item);
                comp.truncated = true;
                break;
            }
            items[n_items++] = item;
        }
        vbuf_free(&probe);
    }
    value_map_builder_t *span = val_map_new();
    val_map_put(span, "start", val_int(comp.start));
    val_map_put(span, "end", val_int(comp.end));
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "candidates", val_list(items, (size_t)n_items));
    val_map_put(b, "span", val_map_finish(span));
    if (detail) {
        // Where the cursor sits: the method and the declared argument slot
        // it fills, all none outside an argument position.
        value_map_builder_t *ctx = val_map_new();
        val_map_put(ctx, "method", comp.has_context ? val_str(comp.ctx_method) : val_none());
        val_map_put(ctx, "arg_index",
                    comp.has_context && comp.ctx_arg_index >= 0 ? val_int(comp.ctx_arg_index) : val_none());
        val_map_put(ctx, "arg_name", comp.ctx_arg_name ? val_str(comp.ctx_arg_name) : val_none());
        val_map_put(b, "context", val_map_finish(ctx));
    }
    // Whether candidates were dropped (the item table or the pool filled),
    // in both shapes, so a caller can say "more..." instead of implying
    // the list is complete.
    val_map_put(b, "truncated", val_bool(comp.truncated));
    completion_free(&comp); // every string above was copied by val_str
    return val_map_finish(b);
}

// `shell.expand(text)` — expand a template (`${expr}`, `${expr:08x}`,
// `$name`) against the globals, as a command line's "..." argument is.
static DEF_METHOD(shell_method_expand) {
    if (argc < 1 || argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("shell.expand: expected (text)");
    return gs_lua_expand(argv[0].s, 0, NULL, NULL);
}

// `shell.script_run(path)` — run a Lua file, so `require` and `dofile`
// paths inside it resolve relative to it. VK_NONE on success, VK_ERROR if
// it failed (the failure has been reported).
static DEF_METHOD(shell_method_script_run) {
    if (argc < 1 || argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("shell.script_run: expected (path)");
    const char *path = argv[0].s;
    if (job_defer_request(JOB_FORM_FILE, path, "shell.script_run: the script failed"))
        return val_none();
    if (gs_lua_run_file(path) < 0)
        return val_err("shell.script_run: '%s' failed", path);
    return val_none();
}

// `shell.eval(text)` — run a (possibly multi-line) Lua chunk.
static DEF_METHOD(shell_method_eval) {
    if (argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("shell.eval: expected (text)");
    if (job_defer_request(JOB_FORM_CHUNK, argv[0].s, "shell.eval: script failed"))
        return val_none();
    if (gs_lua_run_source(argv[0].s) < 0)
        return val_err("shell.eval: script failed");
    return val_none();
}

// `shell.lua(text)` — run Lua source exactly as the terminal runs a line it
// classifies as Lua (gs.shell_lua): an expression's results print as the
// terminal prints them.  VK_NONE on success, VK_ERROR when the chunk failed
// (the failure has been reported).
static DEF_METHOD(shell_method_lua) {
    if (argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("shell.lua: expected (text)");
    if (job_defer_request(JOB_FORM_LUA, argv[0].s, "shell.lua: chunk failed"))
        return val_none();
    if (gs_lua_run_lua(argv[0].s) < 0)
        return val_err("shell.lua: chunk failed");
    return val_none();
}

// `shell.interrupt()` — stop the running scheduler and cancel the
// running script, which unwinds at its next cancel check. Equivalent
// to the terminal's Ctrl-C path, exposed as a method so JS callers
// route through `object_eval` like every other interaction.
//
// Scope: what it stops is the scheduler and scripts (the caller's
// job and modes when a client asks).  A single long-running native method
// that neither runs the scheduler nor polls for cancellation (a large
// files.cp, say) is not interrupted; it finishes, and the interrupt takes
// effect at the next check.
static DEF_METHOD(shell_method_interrupt) {
    // "Cancel my job, or stop my mode": the client being served owns what
    // it interrupts and nothing else.  Outside a request (client 0: the
    // headless REPL's own line) it is the old unconditional stop.
    uint32_t client = platform_current_client();
    if (client == 0) {
        scheduler_t *s = system_scheduler();
        if (s)
            scheduler_stop(s);
        gs_lua_interrupt();
        return val_none();
    }
    // From inside a script it is the script asking: stop my run, not me.
    if (!job_serving_call())
        job_cancel_client(client);
    job_glue_stop_modes(client);
    return val_none();
}

// `shell.usage(path)` — {signature, arg_spans, text} (usage.c); `help`
// prints the text.
static DEF_METHOD(shell_method_usage) {
    return object_usage(argv[0].s);
}

// `shell.highlight(text)` — syntax classes for a line or block (highlight.c):
// what the console colours as the user types.
static DEF_METHOD(shell_method_highlight) {
    return shell_highlight(argv[0].s ? argv[0].s : "");
}

// `shell.needs_continuation(text)` — true while `text` is an unfinished Lua
// chunk (a command line never is), so a console knows whether Enter
// submits or breaks the line.
static DEF_METHOD(shell_method_needs_continuation) {
    return val_bool(gs_lua_needs_continuation(argv[0].s ? argv[0].s : ""));
}

// A method example passes when shell.highlight finds nothing unresolved in it.
static bool example_resolves(const char *example) {
    value_t spans = shell_highlight(example);
    bool ok = spans.kind == VK_LIST;
    for (size_t i = 0; ok && i < spans.list.len; i++) {
        const value_t *cls = value_map_get(&spans.list.items[i], "class");
        if (cls && cls->kind == VK_STRING && cls->s && strcmp(cls->s, "unknown") == 0)
            ok = false;
    }
    value_free(&spans);
    return ok;
}

// `shell.lint_members()` — the doc-completeness lint (lint.c), with the
// examples checked against the live tree.
static DEF_METHOD(shell_method_lint_members) {
    return object_lint_members(example_resolves);
}

// `shell.keywords` — [{word, syntax}] for every keyword (parse.c's table).
static DEF_GETTER(shell_get_keywords) {
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (size_t i = 0; i < object_keyword_count(); i++) {
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "word", val_str(object_keyword(i)));
        val_map_put(b, "syntax", val_str(object_keyword_syntax(i)));
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// === Class descriptor =====================================================

static const arg_decl_t shell_usage_args[] = {
    {.name = "path", .kind = VK_STRING, .doc = "Path of a method, attribute or node"},
};

static const arg_decl_t shell_text_args[] = {
    {.name = "text", .kind = VK_STRING, .doc = "A terminal line or a Lua chunk"},
};

static const arg_decl_t shell_run_args[] = {
    {.name = "line", .kind = VK_STRING, .doc = "A terminal line: a command line or a Lua chunk"},
};

static const value_t shell_false = {.kind = VK_BOOL, .b = false};

static const arg_decl_t shell_complete_args[] = {
    {.name = "line", .kind = VK_STRING, .doc = "Input line to complete"},
    {.name = "cursor",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Cursor position in line (a byte offset)",
     .default_doc = "the end of the line"},
    {.name = "detail",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &shell_false,
     .doc = "Return {text, kind, doc} candidates and the argument context"},
};

static const arg_decl_t shell_expand_args[] = {
    {.name = "text", .kind = VK_STRING, .doc = "A template: ${expr}, ${expr:08x}, $name"},
};

static const arg_decl_t shell_script_run_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Script file path"},
};

static const arg_decl_t shell_eval_args[] = {
    {.name = "text", .kind = VK_STRING, .doc = "Lua source (may span multiple lines)"},
};

static const member_t shell_members[] = {
    {.kind = MK_ATTR,
     .name = "prompt",
     .doc = "Current shell prompt text",
     .attr = {.type = VK_STRING, .get = shell_get_prompt, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "running",
     .doc = "True while the scheduler is running",
     .attr = {.type = VK_BOOL, .get = shell_get_running, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "vars",
     .doc = "The vars table (--var NAME=VALUE) as 'name=value' entries",
     .attr = {.type = VK_LIST, .get = shell_get_vars, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "keywords",
     .doc = "Every keyword with its one-line syntax: [{word, syntax}]",
     .attr = {.type = VK_LIST, .get = shell_get_keywords, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "lint_members",
     .flags = M_CAT_INTERNAL,
     .doc = "Documentation gaps in the live tree: '<path>: <rule>' lines",
     .method = {.args = NULL, .nargs = 0, .result = VK_LIST, .fn = shell_method_lint_members}},
    {.kind = MK_METHOD,
     .name = "usage",
     .doc = "Usage of a path as {signature, arg_spans, text}; help prints the text",
     .method = {METHOD_ARGS(shell_usage_args), .result = VK_MAP, .fn = shell_method_usage}},
    {.kind = MK_METHOD,
     .name = "needs_continuation",
     .doc = "True while text is an unfinished Lua chunk",
     .method = {.ui_flags = MM_HIDDEN,
                METHOD_ARGS(shell_text_args),
                .result = VK_BOOL,
                .fn = shell_method_needs_continuation}},
    {.kind = MK_METHOD,
     .name = "highlight",
     .doc = "Syntax classes of a terminal line or Lua chunk: a list of {start, end, class} spans (UTF-8 byte offsets)",
     .method = {.ui_flags = MM_HIDDEN, METHOD_ARGS(shell_text_args), .result = VK_LIST, .fn = shell_method_highlight}},
    {.kind = MK_METHOD,
     .name = "run",
     .doc = "Run one terminal line (a command line or Lua); returns the new prompt or VK_ERROR",
     .method = {.ui_flags = MM_HIDDEN, METHOD_ARGS(shell_run_args), .result = VK_STRING, .fn = shell_method_run}},
    {.kind = MK_METHOD,
     .name = "complete",
     .doc = "Tab completion: {candidates, span:{start,end}, truncated, context} for a partial line; with detail, "
            "candidates are "
            "{text, kind, doc} and a context says which method argument the cursor is in", .method =
         {.ui_flags = MM_HIDDEN, METHOD_ARGS(shell_complete_args), .result = VK_MAP, .fn = shell_method_complete}},
    {.kind = MK_METHOD,
     .name = "expand",
     .doc = "Expand a template's ${expr} and $name references",
     .method = {METHOD_ARGS(shell_expand_args), .result = VK_STRING, .fn = shell_method_expand}},
    {.kind = MK_METHOD,
     .name = "script_run",
     .doc = "Run a Lua script file; an error aborts it",
     .method = {METHOD_ARGS(shell_script_run_args), .result = VK_NONE, .fn = shell_method_script_run}},
    {.kind = MK_METHOD,
     .name = "eval",
     .doc = "Run a (possibly multi-line) Lua chunk",
     .method = {METHOD_ARGS(shell_eval_args), .result = VK_NONE, .fn = shell_method_eval}},
    {.kind = MK_METHOD,
     .name = "lua",
     .doc = "Run Lua source on the script state; an expression's results are printed",
     .method = {METHOD_ARGS(shell_eval_args), .result = VK_NONE, .fn = shell_method_lua}},
    {.kind = MK_METHOD,
     .name = "interrupt",
     .doc = "Stop the running scheduler and cancel the caller's running script (Ctrl-C path)",
     .method = {.ui_flags = MM_HIDDEN, .args = NULL, .nargs = 0, .result = VK_NONE, .fn = shell_method_interrupt}},
    // `shell.alias` and `shell.command` are attached at runtime by
    // shell_class_register; the resolver finds them through
    // find_attached_child, without a declaration here.
};

const class_desc_t shell_class = {
    .name = "shell",
    .members = shell_members,
    .n_members = sizeof(shell_members) / sizeof(shell_members[0]),
    .doc = "The shell: the terminal's lines, scripts, aliases and commands",
};

void shell_class_register(void) {
    struct object *shell_obj = object_new(&shell_class, NULL, "shell");
    if (!shell_obj)
        return;
    object_set_order(shell_obj, OBJ_ORDER_SHELL);
    object_attach(object_root(), shell_obj);
    struct object *alias = object_new(&shell_alias_class, NULL, "alias");
    if (alias)
        object_attach(shell_obj, alias);
    struct object *command = object_new(&shell_command_class, NULL, "command");
    if (command)
        object_attach(shell_obj, command);
}
