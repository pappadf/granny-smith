// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// gs_lua.c -- the Lua state and the bridge from Lua to the object tree.
//
// Shape (docs/internals/core/lua/lua.md):
//   * A NODE PROXY is a userdata holding path text.  Indexing it appends a
//     segment and resolves the path: a child or a collection entry is a new
//     proxy, an attribute is read (node_get) and pushed as a Lua value, a
//     method is a callable proxy.  Assigning through it is node_set; calling
//     it is node_call.  Proxies hold text, not node_t, so a binding survives
//     machine.boot the way an alias does.
//   * VALUES cross in both directions through push_value / to_value: lists
//     are 1-based sequences, maps are tables whose insertion order `pairs`
//     keeps, bytes are strings, enums are their labels, VK_OBJECT is a proxy,
//     VK_ERROR is raised.
//   * The root's children are reachable as globals through _G's __index;
//     declaring a global that names one is refused.
//   * The embedded library gs_lua_lib.lua (gs.try, F"...", ...) runs when
//     the state is made.

#include "gs_lua.h"
#include "platform_clock.h" // host_time_ms

#include "alias.h"
#include "object.h"
#include "out.h"
#include "parse.h"
#include "platform_hooks.h"
#include "syntax.h"
#include "value.h"
#include "value_format.h"
#include "job/job.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gs_lua_lib.h" // gs_lua_lib_lua[]: the embedded library, and gs_lua_libs[]: lib/*.lua (bin2c)

// --- State ------------------------------------------------------------------

static lua_State *s_L; // the one state; made on first use
static gs_lua_reporter_fn s_reporter; // where a failed chunk's report goes
static volatile int s_interrupt; // gs_lua_interrupt() was called

// The job layer (job/job.h).  Weak: a unit suite links the bridge without
// it, and every tree call is then a plain call that never suspends.
job_call_mark_t job_task_call_begin(bool can_suspend) __attribute__((weak));
bool job_task_call_end(job_call_mark_t mark) __attribute__((weak));
bool job_call_take_failure(char *err, size_t cap) __attribute__((weak));
bool job_call_take_answer(value_t *out) __attribute__((weak));
bool job_current_cancelled(void) __attribute__((weak));

// The coroutine of the job task running now (NULL: none), and when its
// time slice began.  Only that coroutine suspends: a coroutine a script
// made itself yields to the script, never to the drain.
static lua_State *s_task_co;
static double s_slice_t0;
#define SLICE_MS 4.0

// Registry keys (their addresses): the `none` sentinel, the quit and
// interrupt signals, the map-order side table.
static const char K_NONE, K_QUIT, K_INTERRUPT, K_MAPORDER;

// Metatable names.
#define MT_NODE  "gs.node"
#define MT_ERROR "gs.error"
#define MT_BYTES "gs.bytes"
#define MT_MAP   "gs.map"

// The directory of the file each running chunk came from, innermost last:
// what a relative `require` resolves against.
#define DIR_STACK_MAX 32
static char *s_dirs[DIR_STACK_MAX];
static int s_ndirs;

// Node proxy: path text, and whether it names a method (callable).
typedef struct {
    bool method;
    char path[];
} gsl_node_t;

// Bytes argument (gs.bytes): a buffer the tree receives as VK_BYTES.
typedef struct {
    size_t n;
    uint8_t p[];
} gsl_bytes_t;

// --- Errors -----------------------------------------------------------------

// Push an error object: a table {text = ...} with the gs.error metatable.
static void push_error_object(lua_State *L, const char *text) {
    lua_createtable(L, 0, 2);
    lua_pushstring(L, text ? text : "error");
    lua_setfield(L, -2, "text");
    lua_pushstring(L, "error");
    lua_setfield(L, -2, "kind");
    luaL_setmetatable(L, MT_ERROR);
}

// Raise a tree error with the given text (never returns).
static int raise_text(lua_State *L, const char *text) {
    push_error_object(L, text);
    return lua_error(L);
}

// Raise a VK_ERROR, freeing it first (never returns).
static int raise_value(lua_State *L, value_t *err) {
    push_error_object(L, err->err);
    value_free(err);
    return lua_error(L);
}

// tostring(err) is its text.
static int error_tostring(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "text");
    if (lua_type(L, -1) != LUA_TSTRING)
        lua_pushstring(L, "error");
    return 1;
}

// --- Paths and proxies ------------------------------------------------------

static gsl_node_t *check_node(lua_State *L, int idx) {
    return (gsl_node_t *)luaL_checkudata(L, idx, MT_NODE);
}

static gsl_node_t *test_node(lua_State *L, int idx) {
    return (gsl_node_t *)luaL_testudata(L, idx, MT_NODE);
}

// Push a proxy for `path`.
static void push_node(lua_State *L, const char *path, bool method) {
    size_t n = strlen(path);
    gsl_node_t *nd = (gsl_node_t *)lua_newuserdatauv(L, sizeof(*nd) + n + 1, 0);
    nd->method = method;
    memcpy(nd->path, path, n + 1);
    luaL_setmetatable(L, MT_NODE);
}

// True when `s` is a bare identifier segment (what `path.name` can spell).
static bool is_identifier(const char *s) {
    if (!*s)
        return false;
    for (const char *p = s; *p; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok)
            return false;
    }
    return true;
}

// Append the key at stack index `kidx` to `base` as one path segment:
// `.name`, `[N]` or `["key"]`.  False (with a message pushed) when the key
// cannot be a segment.
static bool child_path(lua_State *L, const char *base, int kidx, char *out, size_t cap) {
    int n;
    if (lua_type(L, kidx) == LUA_TSTRING) {
        const char *key = lua_tostring(L, kidx);
        if (strchr(key, '"'))
            goto bad;
        if (is_identifier(key))
            n = snprintf(out, cap, "%s%s%s", base, *base ? "." : "", key);
        else
            n = snprintf(out, cap, "%s[\"%s\"]", base, key);
    } else if (lua_isinteger(L, kidx)) {
        n = snprintf(out, cap, "%s[%lld]", base, (long long)lua_tointeger(L, kidx));
    } else {
        goto bad;
    }
    if (n < 0 || (size_t)n >= cap) {
        lua_pushfstring(L, "path too long under '%s'", base);
        return false;
    }
    return true;
bad:
    lua_pushfstring(L, "'%s' cannot be indexed with a %s", base, luaL_typename(L, kidx));
    return false;
}

static void push_value(lua_State *L, value_t *v);

// Push what the already-resolved node `nd` at `path` names: a proxy for an
// object, a child or a method; the value for an attribute.  Raises when
// nothing is there.  The caller resolved it once; this does not again.
static int push_resolved(lua_State *L, const char *path, node_t nd) {
    if (!node_valid(nd)) {
        lua_pushfstring(L, "no such path '%s'", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    if (nd.member == NULL) {
        push_node(L, path, false);
        return 1;
    }
    if (nd.member->kind == MK_CHILD) {
        // Validate the child now (an empty collection slot is an error at
        // the read, as it is in the terminal), then hand out the proxy.  An
        // index-less collection stays a proxy too, so `entries[id]` is a path
        // index; `#entries` and gs.list(entries) read it as a list.
        value_t v = node_get(nd);
        if (val_is_error(&v))
            return raise_value(L, &v);
        value_free(&v);
        push_node(L, path, false);
        return 1;
    }
    if (nd.member->kind == MK_METHOD) {
        push_node(L, path, true);
        return 1;
    }
    value_t v = node_get(nd);
    push_value(L, &v);
    return 1;
}

// Resolve `path` and push what it names (push_resolved)
static int push_path(lua_State *L, const char *path) {
    return push_resolved(L, path, object_resolve(object_root(), path));
}

// --- Tree calls that may suspend the task ------------------------------------

// Whether a C function running on `L` may yield to the drain: it runs on the
// task's own coroutine and nothing between it and the resume is a C call
// without a continuation.
static bool can_suspend(lua_State *L) {
    return L == s_task_co && lua_isyieldable(L);
}

static job_call_mark_t call_begin(lua_State *L) {
    if (job_task_call_begin)
        return job_task_call_begin(can_suspend(L));
    return (job_call_mark_t){0};
}

static bool call_end(job_call_mark_t mark) {
    return job_task_call_end ? job_task_call_end(mark) : false;
}

static int raise_text(lua_State *L, const char *text);

// After a tree call, whether or not the task suspended: a leaf that
// answered later and failed raises its failure; one that succeeded replaces
// the provisional value on top of the stack (when `has_value`) with its
// answer.  A cancelled job unwinds here.
static void take_deferred(lua_State *L, bool has_value) {
    char err[256];
    if (job_call_take_failure && job_call_take_failure(err, sizeof err))
        raise_text(L, err);
    value_t answer;
    if (job_call_take_answer && job_call_take_answer(&answer)) {
        if (has_value) {
            lua_pop(L, 1);
            push_value(L, &answer);
        } else {
            value_free(&answer);
        }
    }
}

static void raise_interrupt(lua_State *L);

// The continuation of a call that suspended: one result (the provisional
// value) on top.
static int call_resumed_k(lua_State *L, int status, lua_KContext ctx) {
    (void)status;
    if (job_current_cancelled && job_current_cancelled())
        raise_interrupt(L);
    take_deferred(L, ctx != 0);
    return ctx != 0 ? 1 : 0;
}

// Finish a tree call whose result (if `has_value`) is on top: suspend the
// task when the call must be waited for, else take a deferred answer now.
static int call_finish(lua_State *L, job_call_mark_t mark, bool has_value) {
    if (call_end(mark))
        return lua_yieldk(L, 0, has_value ? 1 : 0, call_resumed_k);
    take_deferred(L, has_value);
    return has_value ? 1 : 0;
}

// proxy[key]: the child path, resolved.  A string key that is not a member
// may be a collection's key (`volumes["docs"]`): the bracket form is tried
// before giving up.
static int node_index(lua_State *L) {
    gsl_node_t *nd = check_node(L, 1);
    char path[OBJ_PATH_MAX];
    if (!child_path(L, nd->path, 2, path, sizeof path))
        return raise_text(L, lua_tostring(L, -1));
    // One resolve, its result handed on, so push_path does not resolve the
    // path a second time
    node_t res = object_resolve(object_root(), path);
    if (lua_type(L, 2) == LUA_TSTRING && !node_valid(res)) {
        char keyed[OBJ_PATH_MAX];
        int n = snprintf(keyed, sizeof keyed, "%s[\"%s\"]", nd->path, lua_tostring(L, 2));
        if (n > 0 && (size_t)n < sizeof keyed) {
            node_t kres = object_resolve(object_root(), keyed);
            if (node_valid(kres))
                return push_resolved(L, keyed, kres);
        }
    }
    return push_resolved(L, path, res);
}

static bool to_value(lua_State *L, int idx, value_t *out);

// The declared kind of a method's argument slot `i` (the rest slot's for
// the tail), or VK_NONE when undeclared.
static value_kind_t slot_kind(node_t n, int i) {
    const arg_decl_t *args = n.member->method.args;
    int nargs = n.member->method.nargs;
    if (!args || nargs == 0)
        return VK_NONE;
    if (i < nargs)
        return args[i].kind;
    if (args[nargs - 1].validation_flags & OBJ_ARG_REST)
        return args[nargs - 1].kind;
    return VK_NONE;
}

// The declared kind of a method's named argument, or VK_NONE.
static value_kind_t named_slot_kind(node_t n, const char *name) {
    const arg_decl_t *args = n.member->method.args;
    for (int i = 0; i < n.member->method.nargs; i++)
        if (strcmp(args[i].name, name) == 0)
            return args[i].kind;
    return VK_NONE;
}

// Convert the Lua value at `idx` for a slot of `kind`: a Lua string going
// to a bytes slot keeps every byte (a tree bytes value arrived as one).
static bool to_slot_value(lua_State *L, int idx, value_kind_t kind, value_t *out) {
    if (kind == VK_BYTES && lua_type(L, idx) == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, idx, &n);
        *out = val_bytes(s, n);
        return true;
    }
    return to_value(L, idx, out);
}

// proxy[key] = v: node_set on the attribute.
static int node_newindex(lua_State *L) {
    gsl_node_t *nd = check_node(L, 1);
    char path[OBJ_PATH_MAX];
    if (!child_path(L, nd->path, 2, path, sizeof path))
        return raise_text(L, lua_tostring(L, -1));
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n)) {
        lua_pushfstring(L, "no such path '%s'", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    if (n.member == NULL || n.member->kind != MK_ATTR) {
        lua_pushfstring(L, "'%s' is not an attribute", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_t v;
    if (!to_slot_value(L, 3, n.member->attr.type, &v))
        return raise_text(L, lua_tostring(L, -1));
    job_call_mark_t mark = call_begin(L);
    value_t r = node_set(n, v); // consumes v
    if (val_is_error(&r)) {
        call_end(mark);
        return raise_value(L, &r);
    }
    value_free(&r);
    return call_finish(L, mark, false);
}

// True when the table at `idx` carries named arguments: non-empty, every
// key a string, and not a map (a table from the tree, or one gs.map tagged,
// is a value).  An empty table or a sequence is a positional argument.
static bool table_is_named(lua_State *L, int idx) {
    idx = lua_absindex(L, idx);
    if (lua_getmetatable(L, idx)) {
        luaL_getmetatable(L, MT_MAP);
        bool is_map = lua_rawequal(L, -1, -2);
        lua_pop(L, 2);
        if (is_map)
            return false;
    }
    lua_pushnil(L);
    if (!lua_next(L, idx))
        return false;
    bool named = lua_type(L, -2) == LUA_TSTRING;
    lua_pop(L, 2);
    return named;
}

// A tree value kept whole across a suspension (the command form prints it
// with its presentation, which a Lua value would not keep).
#define MT_VALUE "gs.value"

static int value_gc(lua_State *L) {
    value_t *v = (value_t *)luaL_checkudata(L, 1, MT_VALUE);
    value_free(v);
    memset(v, 0, sizeof *v);
    return 0;
}

static void push_boxed(lua_State *L, value_t v) {
    value_t *box = (value_t *)lua_newuserdatauv(L, sizeof *box, 0);
    *box = v;
    luaL_setmetatable(L, MT_VALUE);
}

// Print a tree value as the terminal prints one (shell.c), or as plain text
// where the shell is not linked (a unit suite).
void shell_print_value(const value_t *v) __attribute__((weak));
static void print_tree_value(const value_t *v) {
    if (shell_print_value) {
        shell_print_value(v);
        return;
    }
    if (v->kind == VK_NONE)
        return;
    vbuf_t b = {0};
    value_format(v, VFMT_TEXT, &b);
    out_write(b.p ? b.p : "", b.len);
    out_putc('\n');
    vbuf_free(&b);
}

// The continuation of a printing call that suspended: the provisional value
// boxed on top.
static int show_resumed_k(lua_State *L, int status, lua_KContext ctx) {
    (void)status;
    (void)ctx;
    if (job_current_cancelled && job_current_cancelled())
        raise_interrupt(L);
    char err[256];
    if (job_call_take_failure && job_call_take_failure(err, sizeof err))
        raise_text(L, err);
    value_t answer;
    if (job_call_take_answer && job_call_take_answer(&answer)) {
        print_tree_value(&answer);
        value_free(&answer);
    } else {
        print_tree_value((value_t *)luaL_checkudata(L, -1, MT_VALUE));
    }
    return 0;
}

// node_call on the method at `path` with the arguments at [first, top]:
// positional, and, when the last is a table of string keys, those as the
// named arguments.  `show` prints the result as the terminal does instead of
// returning it.
static int call_node(lua_State *L, const char *path, int first, bool show) {
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n) || !n.member || n.member->kind != MK_METHOD) {
        lua_pushfstring(L, "no such method '%s'", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    int top = lua_gettop(L);
    int last = top;
    bool has_named =
        top >= first && lua_type(L, top) == LUA_TTABLE && !luaL_testudata(L, top, MT_NODE) && table_is_named(L, top);
    if (has_named)
        last = top - 1;
    int pc = last - first + 1;
    if (pc > OBJ_BIND_MAX_ARGS)
        return raise_text(L, "too many arguments");
    value_t pos[OBJ_BIND_MAX_ARGS];
    named_arg_t named[OBJ_BIND_MAX_ARGS];
    int nn = 0;
    bool ok = true;
    int i;
    for (i = 0; i < pc; i++) {
        if (!to_slot_value(L, first + i, slot_kind(n, i), &pos[i])) {
            ok = false;
            break;
        }
    }
    if (ok && has_named) {
        lua_pushnil(L);
        while (lua_next(L, top)) {
            if (lua_type(L, -2) != LUA_TSTRING) {
                lua_pop(L, 2);
                lua_pushstring(L, "named arguments need string keys");
                ok = false;
                break;
            }
            if (nn >= OBJ_BIND_MAX_ARGS) {
                lua_pop(L, 2);
                lua_pushstring(L, "too many named arguments");
                ok = false;
                break;
            }
            named[nn].name = lua_tostring(L, -2); // stays alive: the table holds the key
            if (!to_slot_value(L, -1, named_slot_kind(n, named[nn].name), &named[nn].value)) {
                lua_remove(L, -2); // the value; the message stays on top
                lua_remove(L, -2); // the key
                ok = false;
                break;
            }
            nn++;
            lua_pop(L, 1);
        }
    }
    value_t r;
    job_call_mark_t mark = {0};
    if (ok) {
        mark = call_begin(L);
        if (nn > 0) {
            value_t bound[OBJ_BIND_MAX_ARGS];
            int bc = 0;
            value_t e = node_bind_args(n, pc, pos, nn, named, bound, &bc);
            if (val_is_error(&e))
                r = e;
            else
                r = node_call(n, bc, bound);
        } else {
            r = node_call(n, pc, pos);
        }
    }
    for (int k = 0; k < i; k++)
        value_free(&pos[k]);
    for (int k = 0; k < nn; k++)
        value_free(&named[k].value);
    if (!ok)
        return raise_text(L, lua_tostring(L, -1));
    if (val_is_error(&r)) {
        call_end(mark);
        take_deferred(L, false);
        return raise_value(L, &r);
    }
    if (!show) {
        push_value(L, &r);
        return call_finish(L, mark, true);
    }
    push_boxed(L, r);
    if (call_end(mark))
        return lua_yieldk(L, 0, 0, show_resumed_k);
    show_resumed_k(L, LUA_OK, 0);
    return 0;
}

// proxy(...): call_node on the proxy's method.
static int node_call_mm(lua_State *L) {
    gsl_node_t *nd = check_node(L, 1);
    if (!nd->method) {
        lua_pushfstring(L, "'%s' is not a method", nd->path);
        return raise_text(L, lua_tostring(L, -1));
    }
    return call_node(L, nd->path, 2, false);
}

// #proxy: the length of what the path reads (a collection's entries, a
// list or string attribute).
static int node_len(lua_State *L) {
    gsl_node_t *nd = check_node(L, 1);
    node_t n = object_resolve(object_root(), nd->path);
    if (!node_valid(n)) {
        lua_pushfstring(L, "no such path '%s'", nd->path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_t v = node_get(n);
    if (val_is_error(&v))
        return raise_value(L, &v);
    lua_Integer len;
    if (v.kind == VK_LIST)
        len = (lua_Integer)v.list.len;
    else if (v.kind == VK_MAP)
        len = (lua_Integer)v.map.len;
    else if (v.kind == VK_STRING)
        len = (lua_Integer)(v.s ? strlen(v.s) : 0);
    else if (v.kind == VK_BYTES)
        len = (lua_Integer)v.bytes.n;
    else {
        value_free(&v);
        lua_pushfstring(L, "'%s' has no length", nd->path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_free(&v);
    lua_pushinteger(L, len);
    return 1;
}

// tostring(proxy): its path.
static int node_tostring(lua_State *L) {
    gsl_node_t *nd = check_node(L, 1);
    lua_pushstring(L, nd->path);
    return 1;
}

// Two proxies are equal when they name the same path.
static int node_eq(lua_State *L) {
    gsl_node_t *a = test_node(L, 1);
    gsl_node_t *b = test_node(L, 2);
    lua_pushboolean(L, a && b && strcmp(a->path, b->path) == 0);
    return 1;
}

// --- Values: tree -> Lua ------------------------------------------------------

// Push `v` without consuming it.  A VK_ERROR is pushed as an error object
// (the caller decides whether to raise).
static void push_value_ref(lua_State *L, const value_t *v) {
    switch (v->kind) {
    case VK_NONE:
        lua_pushnil(L);
        return;
    case VK_BOOL:
        lua_pushboolean(L, v->b);
        return;
    case VK_INT:
        lua_pushinteger(L, (lua_Integer)v->i);
        return;
    case VK_UINT:
        lua_pushinteger(L, (lua_Integer)v->u);
        return;
    case VK_FLOAT:
        lua_pushnumber(L, v->f);
        return;
    case VK_STRING:
        lua_pushstring(L, v->s ? v->s : "");
        return;
    case VK_BYTES:
        lua_pushlstring(L, (const char *)v->bytes.p, v->bytes.p ? v->bytes.n : 0);
        return;
    case VK_ENUM:
        if (v->enm.table && v->enm.idx >= 0 && (size_t)v->enm.idx < v->enm.n_table && v->enm.table[v->enm.idx])
            lua_pushstring(L, v->enm.table[v->enm.idx]);
        else
            lua_pushinteger(L, v->enm.idx);
        return;
    case VK_LIST: {
        lua_createtable(L, (int)v->list.len, 0);
        for (size_t i = 0; i < v->list.len; i++) {
            const value_t *it = &v->list.items[i];
            if (it->kind == VK_NONE)
                lua_rawgetp(L, LUA_REGISTRYINDEX, &K_NONE); // no holes in a sequence
            else
                push_value_ref(L, it);
            lua_rawseti(L, -2, (lua_Integer)i + 1);
        }
        return;
    }
    case VK_MAP: {
        lua_createtable(L, 0, (int)v->map.len);
        int t = lua_gettop(L);
        lua_createtable(L, (int)v->map.len, 0); // the insertion order
        for (size_t i = 0; i < v->map.len; i++) {
            const struct value_entry *e = &v->map.entries[i];
            push_value_ref(L, &e->val);
            lua_setfield(L, t, e->key);
            lua_pushstring(L, e->key);
            lua_rawseti(L, -2, (lua_Integer)i + 1);
        }
        // registry[K_MAPORDER][table] = order (weak keys)
        lua_rawgetp(L, LUA_REGISTRYINDEX, &K_MAPORDER);
        lua_pushvalue(L, t);
        lua_pushvalue(L, -3);
        lua_rawset(L, -3);
        lua_pop(L, 2); // the side table and the order
        luaL_setmetatable(L, MT_MAP);
        return;
    }
    case VK_OBJECT: {
        char path[OBJ_PATH_MAX];
        object_compute_path(v->obj, path, sizeof path);
        push_node(L, path, false);
        return;
    }
    case VK_ERROR:
        push_error_object(L, v->err);
        return;
    }
    lua_pushnil(L);
}

// Push `v` and free it; a VK_ERROR is raised instead.
static void push_value(lua_State *L, value_t *v) {
    if (val_is_error(v)) {
        raise_value(L, v);
        return;
    }
    push_value_ref(L, v);
    value_free(v);
}

// pairs(map) walks the insertion order the tree gave the map.
static int map_next(lua_State *L) {
    // upvalue 1: the order table; upvalue 2: the map
    lua_Integer i = lua_tointeger(L, lua_upvalueindex(3)) + 1;
    lua_rawgeti(L, lua_upvalueindex(1), i);
    if (lua_isnil(L, -1))
        return 1;
    lua_pushinteger(L, i);
    lua_replace(L, lua_upvalueindex(3));
    lua_pushvalue(L, -1);
    lua_gettable(L, lua_upvalueindex(2));
    return 2;
}

static int map_pairs(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_MAPORDER);
    lua_pushvalue(L, 1);
    lua_rawget(L, -2);
    if (lua_isnil(L, -1)) {
        // No recorded order (the table was rebuilt): plain next.
        lua_getglobal(L, "next");
        lua_pushvalue(L, 1);
        lua_pushnil(L);
        return 3;
    }
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 0);
    lua_pushcclosure(L, map_next, 3);
    lua_pushvalue(L, 1);
    lua_pushnil(L);
    return 3;
}

// --- Values: Lua -> tree ------------------------------------------------------

// Deepest table nesting to_value converts: the same bound the JSON reader
// keeps (JSON_MAX_DEPTH).  A table that contains itself reaches it at once
// instead of recursing until the C stack overflows.
#define TO_VALUE_MAX_DEPTH 32

static bool to_value_at(lua_State *L, int idx, value_t *out, int depth);

// Convert the Lua value at `idx` into an owned value_t.  False with a
// message pushed when it has no tree shape.
static bool to_value(lua_State *L, int idx, value_t *out) {
    return to_value_at(L, idx, out, 0);
}

// to_value for a value `depth` tables deep
static bool to_value_at(lua_State *L, int idx, value_t *out, int depth) {
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
        *out = val_none();
        return true;
    case LUA_TBOOLEAN:
        *out = val_bool(lua_toboolean(L, idx));
        return true;
    case LUA_TNUMBER:
        if (lua_isinteger(L, idx))
            *out = val_int((int64_t)lua_tointeger(L, idx));
        else
            *out = val_float(lua_tonumber(L, idx));
        return true;
    case LUA_TSTRING:
        *out = val_str(lua_tostring(L, idx));
        return true;
    case LUA_TLIGHTUSERDATA:
        if (lua_touserdata(L, idx) == (void *)&K_NONE) {
            *out = val_none();
            return true;
        }
        break;
    case LUA_TUSERDATA: {
        gsl_node_t *nd = test_node(L, idx);
        if (nd) {
            node_t n = object_resolve(object_root(), nd->path);
            if (!node_valid(n)) {
                lua_pushfstring(L, "no such path '%s'", nd->path);
                return false;
            }
            if (n.member == NULL) {
                *out = val_obj(n.obj);
                return true;
            }
            if (n.member->kind == MK_METHOD) {
                lua_pushfstring(L, "'%s' is a method, not a value", nd->path);
                return false;
            }
            value_t v = node_get(n); // a child's object, or the attribute's value
            if (val_is_error(&v)) {
                lua_pushstring(L, v.err);
                value_free(&v);
                return false;
            }
            *out = v;
            return true;
        }
        gsl_bytes_t *b = (gsl_bytes_t *)luaL_testudata(L, idx, MT_BYTES);
        if (b) {
            *out = val_bytes(b->p, b->n);
            return true;
        }
        break;
    }
    case LUA_TTABLE: {
        // A cycle (t[1] = t, or _G._G) or absurd nesting: refuse it
        if (depth >= TO_VALUE_MAX_DEPTH) {
            lua_pushstring(L, "table nested too deeply (or cyclic)");
            return false;
        }
        // Each level holds a key, a value and the order table on the stack
        if (!lua_checkstack(L, 4)) {
            lua_pushstring(L, "out of Lua stack");
            return false;
        }
        lua_Integer len = (lua_Integer)lua_rawlen(L, idx);
        // Count the keys: a sequence has exactly len integer keys 1..len.
        lua_Integer nkeys = 0;
        bool all_strings = true;
        lua_pushnil(L);
        while (lua_next(L, idx)) {
            nkeys++;
            if (lua_type(L, -2) != LUA_TSTRING)
                all_strings = false;
            lua_pop(L, 1);
        }
        if (nkeys == len) {
            value_t *items = len ? (value_t *)calloc((size_t)len, sizeof(value_t)) : NULL;
            if (len && !items) {
                lua_pushstring(L, "out of memory");
                return false;
            }
            for (lua_Integer i = 1; i <= len; i++) {
                lua_rawgeti(L, idx, i);
                if (!to_value_at(L, -1, &items[i - 1], depth + 1)) {
                    lua_remove(L, -2);
                    for (lua_Integer k = 1; k < i; k++)
                        value_free(&items[k - 1]);
                    free(items);
                    return false;
                }
                lua_pop(L, 1);
            }
            *out = val_list(items, (size_t)len);
            return true;
        }
        if (!all_strings) {
            lua_pushstring(L, "a table argument must be a sequence or have string keys");
            return false;
        }
        value_map_builder_t *b = val_map_new();
        // Keep the tree's order when the table came from the tree.
        lua_rawgetp(L, LUA_REGISTRYINDEX, &K_MAPORDER);
        lua_pushvalue(L, idx);
        lua_rawget(L, -2);
        lua_remove(L, -2);
        if (lua_type(L, -1) == LUA_TTABLE) {
            int order = lua_gettop(L);
            lua_Integer n = (lua_Integer)lua_rawlen(L, order);
            for (lua_Integer i = 1; i <= n; i++) {
                lua_rawgeti(L, order, i); // the key
                lua_pushvalue(L, -1);
                lua_gettable(L, idx); // its value
                if (lua_isnil(L, -1)) {
                    lua_pop(L, 2); // a key removed since: skip it
                    continue;
                }
                value_t v;
                if (!to_value_at(L, -1, &v, depth + 1)) {
                    // the message is on top: drop the value, the key and the order
                    lua_remove(L, -2);
                    lua_remove(L, -2);
                    lua_remove(L, -2);
                    value_t discard = val_map_finish(b);
                    value_free(&discard);
                    return false;
                }
                val_map_put(b, lua_tostring(L, -2), v);
                lua_pop(L, 2);
            }
            lua_pop(L, 1);
        } else {
            lua_pop(L, 1);
            lua_pushnil(L);
            while (lua_next(L, idx)) {
                value_t v;
                if (!to_value_at(L, -1, &v, depth + 1)) {
                    lua_remove(L, -2); // the value
                    lua_remove(L, -2); // the key
                    value_t discard = val_map_finish(b);
                    value_free(&discard);
                    return false;
                }
                val_map_put(b, lua_tostring(L, -2), v);
                lua_pop(L, 1);
            }
        }
        *out = val_map_finish(b);
        return true;
    }
    default:
        break;
    }
    lua_pushfstring(L, "a %s cannot be passed to the object tree", luaL_typename(L, idx));
    return false;
}

// --- The gs module (C half) -----------------------------------------------------

// gs.bytes(int, width) -> the big-endian bytes; gs.bytes(string) -> its bytes.
static int gs_bytes(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, 1, &n);
        gsl_bytes_t *b = (gsl_bytes_t *)lua_newuserdatauv(L, sizeof(*b) + n, 0);
        b->n = n;
        memcpy(b->p, s, n);
        luaL_setmetatable(L, MT_BYTES);
        return 1;
    }
    lua_Integer v = luaL_checkinteger(L, 1);
    lua_Integer w = luaL_checkinteger(L, 2);
    luaL_argcheck(L, w >= 1 && w <= 8, 2, "width must be 1..8");
    gsl_bytes_t *b = (gsl_bytes_t *)lua_newuserdatauv(L, sizeof(*b) + (size_t)w, 0);
    b->n = (size_t)w;
    for (lua_Integer i = 0; i < w; i++)
        b->p[i] = (uint8_t)((uint64_t)v >> (8 * (w - 1 - i)));
    luaL_setmetatable(L, MT_BYTES);
    return 1;
}

static int bytes_tostring(lua_State *L) {
    gsl_bytes_t *b = (gsl_bytes_t *)luaL_checkudata(L, 1, MT_BYTES);
    luaL_Buffer buf;
    luaL_buffinit(L, &buf);
    for (size_t i = 0; i < b->n; i++) {
        char hex[4];
        snprintf(hex, sizeof hex, "%02x", b->p[i]);
        luaL_addstring(&buf, hex);
    }
    luaL_pushresult(&buf);
    return 1;
}

static int bytes_len(lua_State *L) {
    gsl_bytes_t *b = (gsl_bytes_t *)luaL_checkudata(L, 1, MT_BYTES);
    lua_pushinteger(L, (lua_Integer)b->n);
    return 1;
}

// gs.node(path) -> what the path names (a proxy, or an attribute's value).
static int gs_node(lua_State *L) {
    return push_path(L, luaL_checkstring(L, 1));
}

// gs.fmt(path) -> the attribute as plain text (what `${path}` spliced).
static int gs_fmt(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n)) {
        lua_pushfstring(L, "no such path '%s'", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_t v = node_get(n);
    if (val_is_error(&v))
        return raise_value(L, &v);
    vbuf_t b = {0};
    value_format(&v, VFMT_TEXT, &b);
    value_free(&v);
    lua_pushlstring(L, b.p ? b.p : "", b.len);
    vbuf_free(&b);
    return 1;
}

// gs.list(x) -> the list a collection proxy (or a list path) reads as; a
// table is returned as it is.
static int gs_list(lua_State *L) {
    if (lua_type(L, 1) == LUA_TTABLE) {
        lua_settop(L, 1);
        return 1;
    }
    gsl_node_t *nd = check_node(L, 1);
    node_t n = object_resolve(object_root(), nd->path);
    if (!node_valid(n)) {
        lua_pushfstring(L, "no such path '%s'", nd->path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_t v = node_get(n);
    push_value(L, &v);
    return 1;
}

// gs.map(t) -> t, tagged as a map value so a call passes it positionally
// instead of reading it as named arguments.
static int gs_map(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 1);
    luaL_setmetatable(L, MT_MAP);
    return 1;
}

// gs.path(proxy) -> its path text; gs.is_node(x) -> whether x is a proxy.
static int gs_path(lua_State *L) {
    lua_pushstring(L, check_node(L, 1)->path);
    return 1;
}

static int gs_is_node(lua_State *L) {
    lua_pushboolean(L, test_node(L, 1) != NULL);
    return 1;
}

// echo(...) / print(...): the arguments' text, space-separated, one line,
// through the output sink to the client whose script this is.
static int gs_print(lua_State *L) {
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char *s = luaL_tolstring(L, i, &len);
        if (i > 1)
            out_putc(' ');
        out_write(s, len);
        lua_pop(L, 1);
    }
    out_putc('\n');
    return 0;
}

// io.write(...): the arguments' text, nothing added.
static int gs_write(lua_State *L) {
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char *s = luaL_tolstring(L, i, &len);
        out_write(s, len);
        lua_pop(L, 1);
    }
    return 0;
}

// quit(): ask the platform to stop and unwind the script with the quit
// signal, which the runner reports as a clean end.
static int gs_quit(lua_State *L) {
    platform_quit();
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_QUIT);
    return lua_error(L);
}

// --- Globals: the root's children ------------------------------------------------

// _G[name] for a missing global: the root child of that name, if any.
static int globals_index(lua_State *L) {
    if (lua_type(L, 2) != LUA_TSTRING) {
        lua_pushnil(L);
        return 1;
    }
    const char *name = lua_tostring(L, 2);
    if (!is_identifier(name)) {
        lua_pushnil(L);
        return 1;
    }
    node_t n = object_resolve(object_root(), name);
    if (!node_valid(n)) {
        lua_pushnil(L);
        return 1;
    }
    return push_resolved(L, name, n);
}

// _G[name] = v: refused when the name is a root child.
static int globals_newindex(lua_State *L) {
    if (lua_type(L, 2) == LUA_TSTRING) {
        const char *name = lua_tostring(L, 2);
        if (is_identifier(name)) {
            node_t n = object_resolve(object_root(), name);
            if (node_valid(n) && (n.member == NULL || n.member->kind == MK_CHILD))
                return luaL_error(L, "'%s' is an object of the tree; a global cannot shadow it", name);
        }
    }
    lua_rawset(L, 1);
    return 0;
}

// --- Files, directories, require ---------------------------------------------------

// The directory part of `path` ("" when none), malloc'd.
static char *dirname_of(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash)
        return strdup("");
    size_t n = (size_t)(slash - path);
    char *r = (char *)malloc(n + 1);
    if (r) {
        memcpy(r, path, n);
        r[n] = '\0';
    }
    return r;
}

static bool push_dir(const char *file) {
    if (s_ndirs >= DIR_STACK_MAX)
        return false;
    s_dirs[s_ndirs] = dirname_of(file);
    if (!s_dirs[s_ndirs])
        return false;
    s_ndirs++;
    return true;
}

static void pop_dir(void) {
    if (s_ndirs > 0)
        free(s_dirs[--s_ndirs]);
}

// `rel` resolved against the running chunk's directory when relative.
static void resolve_path(const char *rel, char *out, size_t cap) {
    const char *dir = s_ndirs > 0 ? s_dirs[s_ndirs - 1] : "";
    if (rel[0] == '/' || !dir[0])
        snprintf(out, cap, "%s", rel);
    else
        snprintf(out, cap, "%s/%s", dir, rel);
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

// Load the file at `path` and run it with `nargs` arguments already on the
// stack (above the loaded chunk's place), with the directory stack
// maintained around the call.  Leaves `nres` results, or raises.
static void run_file_at(lua_State *L, const char *path, int nargs, int nres) {
    if (luaL_loadfilex(L, path, "t") != LUA_OK) {
        // the message is on top; the arguments are below it
        lua_insert(L, -(nargs + 1));
        lua_pop(L, nargs);
        lua_error(L);
        return;
    }
    lua_insert(L, -(nargs + 1)); // the chunk under its arguments
    if (!push_dir(path)) {
        lua_pop(L, nargs + 1);
        raise_text(L, "require: nesting too deep");
        return;
    }
    int rc = lua_pcall(L, nargs, nres, 0);
    pop_dir();
    if (rc != LUA_OK)
        lua_error(L);
}

// The loader `require` runs for a file the searcher found: upvalue-free,
// the path arrives as the second argument.
static int gs_loader(lua_State *L) {
    const char *path = luaL_checkstring(L, 2);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    run_file_at(L, path, 2, 1);
    return 1;
}

// The searcher: `require "lib.mac"` is lib/mac.lua beside the requiring
// file, else under the current directory.
static int gs_searcher(lua_State *L) {
    size_t n;
    const char *name = luaL_checklstring(L, 1, &n);
    char rel[OBJ_PATH_MAX];
    if (n + 5 > sizeof rel)
        return luaL_error(L, "module name too long");
    for (size_t i = 0; i < n; i++)
        rel[i] = name[i] == '.' ? '/' : name[i];
    memcpy(rel + n, ".lua", 5);
    char path[OBJ_PATH_MAX * 2];
    resolve_path(rel, path, sizeof path);
    if (file_exists(path)) {
        lua_pushcfunction(L, gs_loader);
        lua_pushstring(L, path);
        return 2;
    }
    if (strcmp(path, rel) != 0 && file_exists(rel)) {
        lua_pushcfunction(L, gs_loader);
        lua_pushstring(L, rel);
        return 2;
    }
    lua_pushfstring(L, "\n\tno file '%s'", path);
    return 1;
}

// dofile(path): relative to the running chunk's directory.  Yieldable: a
// task running a file through dofile suspends inside it like anywhere else
// (the directory is popped by the continuation, on success or error).
static int dofile_k(lua_State *L, int status, lua_KContext ctx) {
    pop_dir();
    if (status != LUA_OK && status != LUA_YIELD)
        return lua_error(L); // the error object is on top
    return lua_gettop(L) - (int)ctx;
}

static int gs_dofile(lua_State *L) {
    const char *rel = luaL_checkstring(L, 1);
    char path[OBJ_PATH_MAX * 2];
    resolve_path(rel, path, sizeof path);
    lua_settop(L, 0);
    if (luaL_loadfilex(L, path, "t") != LUA_OK)
        return lua_error(L);
    if (!push_dir(path))
        return raise_text(L, "dofile: nesting too deep");
    int status = lua_pcallk(L, 0, LUA_MULTRET, 0, 0, dofile_k);
    return dofile_k(L, status, 0);
}

// --- Interrupts ---------------------------------------------------------------------

static void raise_interrupt(lua_State *L) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_INTERRUPT);
    lua_error(L);
}

// The count hook: unwind when the script was interrupted or its job
// cancelled; hand the emulator thread back to the drain when the task's
// time slice is spent.
static void count_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    bool cancelled = job_current_cancelled && job_current_cancelled();
    if (s_interrupt || cancelled) {
        s_interrupt = 0;
        raise_interrupt(L);
        return;
    }
    if (L == s_task_co && lua_isyieldable(L) && host_time_ms() - s_slice_t0 >= SLICE_MS)
        lua_yield(L, 0);
}

void gs_lua_interrupt(void) {
    s_interrupt = 1;
}

// --- Reporting ----------------------------------------------------------------------

static void default_reporter(const char *file, int line, const char *msg, const char *text) {
    (void)file;
    (void)line;
    (void)msg;
    fputs(text, stderr);
}

void gs_lua_set_reporter(gs_lua_reporter_fn fn) {
    s_reporter = fn;
}

// Report the error on top of the stack (and pop it).
static void report_error(lua_State *L) {
    const char *msg = lua_tostring(L, -1);
    if (!msg)
        msg = "error";
    size_t n = strlen(msg);
    char *text = (char *)malloc(n + 2);
    if (text) {
        memcpy(text, msg, n);
        text[n] = '\n';
        text[n + 1] = '\0';
        // The message is the first line.
        char *nl = strchr(msg, '\n');
        char first[512];
        size_t fl = nl ? (size_t)(nl - msg) : n;
        if (fl >= sizeof first)
            fl = sizeof first - 1;
        memcpy(first, msg, fl);
        first[fl] = '\0';
        (s_reporter ? s_reporter : default_reporter)("", 0, first, text);
        free(text);
    }
    lua_pop(L, 1);
}

// The message handler of a top-level call: a quit or interrupt signal passes
// through; anything else becomes its text plus a traceback.
static int msgh(lua_State *L) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_QUIT);
    if (lua_rawequal(L, 1, -1)) {
        lua_pop(L, 1);
        return 1;
    }
    lua_pop(L, 1);
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_INTERRUPT);
    if (lua_rawequal(L, 1, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, "script interrupted");
        return 1;
    }
    lua_pop(L, 1);
    const char *msg = luaL_tolstring(L, 1, NULL);
    luaL_traceback(L, L, msg, 1);
    // As for a task (task_failed): a traceback only where a file's code ran.
    if (!strstr(lua_tostring(L, -1), ".lua:"))
        lua_pop(L, 1); // the message stays on top
    return 1;
}

// --- State construction ------------------------------------------------------------

static const luaL_Reg node_mt[] = {
    {"__index",    node_index   },
    {"__newindex", node_newindex},
    {"__call",     node_call_mm },
    {"__tostring", node_tostring},
    {"__eq",       node_eq      },
    {"__len",      node_len     },
    {NULL,         NULL         },
};

// gs._alias(name): the path an alias names, or nil.
static int gs_alias(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    char path[OBJ_PATH_MAX];
    if (alias_lookup_copy(name, path, sizeof path, NULL))
        lua_pushstring(L, path);
    else
        lua_pushnil(L);
    return 1;
}

// --- The command form's helpers (gs_lua_lib.lua: gs.shell_line) --------------

// gs._kind(path): "method", "attr", "child" or "object" -- what `path` names
// -- or nil when it does not resolve.
static int gs_kind(lua_State *L) {
    node_t n = object_resolve(object_root(), luaL_checkstring(L, 1));
    if (!node_valid(n))
        lua_pushnil(L);
    else if (!n.member)
        lua_pushstring(L, "object");
    else if (n.member->kind == MK_METHOD)
        lua_pushstring(L, "method");
    else if (n.member->kind == MK_CHILD)
        lua_pushstring(L, "child");
    else
        lua_pushstring(L, "attr");
    return 1;
}

// gs._show(path): read `path` and print it as the terminal prints a value.
static int gs_show(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n)) {
        lua_pushfstring(L, "unknown command or path '%s'", path);
        return raise_text(L, lua_tostring(L, -1));
    }
    value_t v = node_get(n);
    if (val_is_error(&v))
        return raise_value(L, &v);
    print_tree_value(&v);
    value_free(&v);
    return 0;
}

// gs._call_show(path, ...): call the method and print its result.
static int gs_call_show(lua_State *L) {
    luaL_checkstring(L, 1);
    return call_node(L, lua_tostring(L, 1), 2, true);
}

// gs._lex(line): the command line's lexical shape, from the one lexer
// (syntax.h): a table {kind = "empty"|"invalid"|"assign"|"command"|"expr",
// comment = the 1-based index its comment starts at (nil: none), and for an
// assignment or a command head = its path text, rest = the 1-based index of
// what follows the head or the `=`}.
static int gs_lex(lua_State *L) {
    size_t n = 0;
    const char *s = luaL_checklstring(L, 1, &n);
    script_line_t sl;
    script_line_split(s, s + n, &sl);
    static const char *const kinds[] = {"empty", "invalid", "assign", "command", "expr"};
    lua_createtable(L, 0, 4);
    lua_pushstring(L, kinds[sl.stmt.kind]);
    lua_setfield(L, -2, "kind");
    if (sl.comment) {
        lua_pushinteger(L, (lua_Integer)(sl.comment - s) + 1);
        lua_setfield(L, -2, "comment");
    }
    if (sl.stmt.head) {
        lua_pushlstring(L, sl.stmt.head, (size_t)(sl.stmt.head_end - sl.stmt.head));
        lua_setfield(L, -2, "head");
        lua_pushinteger(L, (lua_Integer)(sl.stmt.rest - s) + 1);
        lua_setfield(L, -2, "rest");
    }
    return 1;
}

// gs._args(text): the argument words of argument-mode text, from the one
// lexer (script_args): a list of {first, last, open} (1-based, inclusive;
// `open` when a quote, brace or parenthesis is still open at the end).
static int gs_args(lua_State *L) {
    size_t n = 0;
    const char *s = luaL_checklstring(L, 1, &n);
    int count = script_args(s, s + n, NULL, 0);
    script_span_t *spans = count ? (script_span_t *)lua_newuserdatauv(L, sizeof(*spans) * (size_t)count, 0) : NULL;
    script_args(s, s + n, spans, count);
    lua_createtable(L, count, 0);
    for (int i = 0; i < count; i++) {
        lua_createtable(L, 3, 0);
        lua_pushinteger(L, (lua_Integer)(spans[i].start - s) + 1);
        lua_rawseti(L, -2, 1);
        lua_pushinteger(L, (lua_Integer)(spans[i].end - s));
        lua_rawseti(L, -2, 2);
        lua_pushboolean(L, spans[i].open);
        lua_rawseti(L, -2, 3);
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

// gs._literal(word): the number a bare word spells (`0x10`, `-3`, `1.5`),
// or nil when it is not a clean numeric literal.
static int gs_literal(lua_State *L) {
    value_t v = parse_literal_whole_string(luaL_checkstring(L, 1), NULL, 0);
    if (val_is_error(&v) || v.kind == VK_STRING || v.kind == VK_NONE) {
        value_free(&v);
        lua_pushnil(L);
        return 1;
    }
    push_value(L, &v);
    return 1;
}

// gs._template_slot(path, index, name): whether the argument (positional
// `index`, 0-based, or named `name`) lands in a template-typed slot, whose
// "..." text the subsystem keeps raw and expands later (a logpoint's
// message).
static int gs_template_slot(lua_State *L) {
    node_t n = object_resolve(object_root(), luaL_checkstring(L, 1));
    lua_Integer idx = luaL_optinteger(L, 2, -1);
    const char *name = luaL_optstring(L, 3, NULL);
    bool tmpl = false;
    if (node_valid(n) && n.member && n.member->kind == MK_METHOD && n.member->method.args) {
        const arg_decl_t *args = n.member->method.args;
        int nargs = n.member->method.nargs;
        int slot = -1;
        if (name) {
            for (int i = 0; i < nargs; i++)
                if (strcmp(args[i].name, name) == 0)
                    slot = i;
        } else if (idx >= 0 && idx < nargs) {
            slot = (int)idx;
        } else if (idx >= 0 && nargs > 0 && (args[nargs - 1].validation_flags & OBJ_ARG_REST)) {
            slot = nargs - 1;
        }
        tmpl = slot >= 0 && (args[slot].validation_flags & OBJ_ARG_TEMPLATE);
    }
    lua_pushboolean(L, tmpl);
    return 1;
}

// gs._command(word): the method path a command word runs (`ls` ->
// files.ls), or nil.  Weak: the command table is the shell's.
bool shell_command_lookup(const char *word, node_t *out, char *target, size_t target_size) __attribute__((weak));
static int gs_command(lua_State *L) {
    char target[256];
    if (shell_command_lookup && shell_command_lookup(luaL_checkstring(L, 1), NULL, target, sizeof target))
        lua_pushstring(L, target);
    else
        lua_pushnil(L);
    return 1;
}

// gs._print_values(...): each value printed as the terminal prints a tree
// value (a proxy as its path's value), nil as nothing.
static int gs_print_values(lua_State *L) {
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        if (lua_isnil(L, i))
            continue;
        gsl_node_t *nd = test_node(L, i);
        if (nd && !nd->method) {
            node_t t = object_resolve(object_root(), nd->path);
            value_t v = node_valid(t) ? node_get(t) : val_err("no such path '%s'", nd->path);
            if (val_is_error(&v))
                return raise_value(L, &v);
            print_tree_value(&v);
            value_free(&v);
            continue;
        }
        value_t v;
        if (!to_value(L, i, &v)) {
            size_t len;
            const char *s = luaL_tolstring(L, i, &len);
            out_write(s, len);
            out_putc('\n');
            lua_pop(L, 2); // the text and to_value's message
            continue;
        }
        print_tree_value(&v);
        value_free(&v);
    }
    return 0;
}

// gs._can_wait(): whether the calling script can be suspended, so that a
// running machine runs on while it waits.  A condition, a template or a
// coroutine the script made itself cannot.
static int gs_can_wait(lua_State *L) {
    lua_pushboolean(L, can_suspend(L));
    return 1;
}

// gs._yield(): give up the rest of the script's time slice; the drain resumes
// it after the next frame.  A library's wait on a running machine.  Does
// nothing where the script cannot be suspended (gs._can_wait).
static int gs_yield(lua_State *L) {
    lua_settop(L, 0);
    return can_suspend(L) ? lua_yieldk(L, 0, 0, call_resumed_k) : 0;
}

// gs[name] for a name `gs` does not hold: the embedded library lib/<name>.lua
// (gs_lua.mk), run on first use and kept as gs.<name>; nil when there is none.
// A library that fails to load raises its error, and is tried again next time.
static int gs_index(lua_State *L) {
    if (lua_type(L, 2) != LUA_TSTRING) {
        lua_pushnil(L);
        return 1;
    }
    const char *name = lua_tostring(L, 2);
    for (size_t i = 0; i < sizeof gs_lua_libs / sizeof gs_lua_libs[0]; i++) {
        if (strcmp(gs_lua_libs[i].name, name) != 0)
            continue;
        lua_pushfstring(L, "=gs.%s", name);
        if (luaL_loadbufferx(L, (const char *)gs_lua_libs[i].data, gs_lua_libs[i].size, lua_tostring(L, -1), "t") !=
            LUA_OK)
            return lua_error(L);
        lua_call(L, 0, 1);
        if (!lua_istable(L, -1))
            return luaL_error(L, "the library gs.%s did not return a table", name);
        lua_pushvalue(L, 2);
        lua_pushvalue(L, -2);
        lua_rawset(L, 1);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

static const luaL_Reg gs_funcs[] = {
    {"_kind",          gs_kind         },
    {"_show",          gs_show         },
    {"_call_show",     gs_call_show    },
    {"_literal",       gs_literal      },
    {"_lex",           gs_lex          },
    {"_args",          gs_args         },
    {"_template_slot", gs_template_slot},
    {"_command",       gs_command      },
    {"_print_values",  gs_print_values },
    {"_alias",         gs_alias        },
    {"_can_wait",      gs_can_wait     },
    {"_yield",         gs_yield        },
    {"bytes",          gs_bytes        },
    {"node",           gs_node         },
    {"fmt",            gs_fmt          },
    {"path",           gs_path         },
    {"list",           gs_list         },
    {"map",            gs_map          },
    {"is_node",        gs_is_node      },
    {NULL,             NULL            },
};

// Open the standard libraries a script may use: no io (host files go
// through `files`), os reduced to the clock and the environment.
static void open_libs(lua_State *L) {
    static const luaL_Reg libs[] = {
        {LUA_GNAME,       luaopen_base     },
        {LUA_LOADLIBNAME, luaopen_package  },
        {LUA_COLIBNAME,   luaopen_coroutine},
        {LUA_TABLIBNAME,  luaopen_table    },
        {LUA_STRLIBNAME,  luaopen_string   },
        {LUA_MATHLIBNAME, luaopen_math     },
        {LUA_UTF8LIBNAME, luaopen_utf8     },
        {LUA_DBLIBNAME,   luaopen_debug    },
        {LUA_OSLIBNAME,   luaopen_os       },
        {NULL,            NULL             },
    };
    for (const luaL_Reg *lib = libs; lib->func; lib++) {
        luaL_requiref(L, lib->name, lib->func, 1);
        lua_pop(L, 1);
    }
    // Lua's debug library moves to `luadebug`, so `debug` is not mistaken
    // for the debugger, which is machine.debug.
    lua_getglobal(L, "debug");
    lua_setglobal(L, "luadebug");
    lua_pushnil(L);
    lua_setglobal(L, "debug");
    static const char *const os_drop[] = {"exit", "execute", "remove", "rename", "tmpname", "setlocale", NULL};
    lua_getglobal(L, "os");
    for (const char *const *p = os_drop; *p; p++) {
        lua_pushnil(L);
        lua_setfield(L, -2, *p);
    }
    lua_pop(L, 1);
    // io.write only.
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, gs_write);
    lua_setfield(L, -2, "write");
    lua_setglobal(L, "io");
    // require: the preload searcher and ours; no package.path, no C modules.
    lua_getglobal(L, "package");
    lua_pushstring(L, "");
    lua_setfield(L, -2, "path");
    lua_pushstring(L, "");
    lua_setfield(L, -2, "cpath");
    // loadlib would load a shared library by explicit path, cpath or not
    lua_pushnil(L);
    lua_setfield(L, -2, "loadlib");
    lua_getfield(L, -1, "searchers");
    lua_pushcfunction(L, gs_searcher);
    lua_rawseti(L, -2, 2);
    lua_pushnil(L);
    lua_rawseti(L, -2, 3);
    lua_pushnil(L);
    lua_rawseti(L, -2, 4);
    lua_pop(L, 2);
    lua_pushcfunction(L, gs_dofile);
    lua_setglobal(L, "dofile");
}

static lua_State *make_state(void) {
    lua_State *L = luaL_newstate();
    if (!L)
        return NULL;
    open_libs(L);
    // Metatables.
    luaL_newmetatable(L, MT_NODE);
    luaL_setfuncs(L, node_mt, 0);
    lua_pop(L, 1);
    luaL_newmetatable(L, MT_ERROR);
    lua_pushcfunction(L, error_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);
    luaL_newmetatable(L, MT_BYTES);
    lua_pushcfunction(L, bytes_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pushcfunction(L, bytes_len);
    lua_setfield(L, -2, "__len");
    lua_pop(L, 1);
    luaL_newmetatable(L, MT_VALUE);
    lua_pushcfunction(L, value_gc);
    lua_setfield(L, -2, "__gc");
    lua_pop(L, 1);
    luaL_newmetatable(L, MT_MAP);
    lua_pushcfunction(L, map_pairs);
    lua_setfield(L, -2, "__pairs");
    lua_pop(L, 1);
    // The map-order side table: weak keys.
    lua_createtable(L, 0, 0);
    lua_createtable(L, 0, 1);
    lua_pushstring(L, "k");
    lua_setfield(L, -2, "__mode");
    lua_setmetatable(L, -2);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &K_MAPORDER);
    // The sentinels.
    lua_pushlightuserdata(L, (void *)&K_NONE);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &K_NONE);
    lua_pushlightuserdata(L, (void *)&K_QUIT);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &K_QUIT);
    lua_pushlightuserdata(L, (void *)&K_INTERRUPT);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &K_INTERRUPT);
    // The gs module.
    luaL_newlib(L, gs_funcs);
    lua_pushlightuserdata(L, (void *)&K_NONE);
    lua_setfield(L, -2, "none");
    lua_pushlightuserdata(L, (void *)&K_QUIT);
    lua_setfield(L, -2, "quit_signal");
    lua_pushlightuserdata(L, (void *)&K_INTERRUPT);
    lua_setfield(L, -2, "interrupt_signal");
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, gs_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "gs");
    // Globals of our own.
    lua_pushcfunction(L, gs_print);
    lua_setglobal(L, "print");
    lua_pushcfunction(L, gs_print);
    lua_setglobal(L, "echo");
    lua_pushcfunction(L, gs_quit);
    lua_setglobal(L, "quit");
    lua_createtable(L, 0, 4);
    lua_pushstring(L, "tmp");
    lua_setfield(L, -2, "TMP_DIR");
    lua_setglobal(L, "vars");
    // The root's children as globals.
    lua_pushglobaltable(L);
    lua_createtable(L, 0, 2);
    lua_pushcfunction(L, globals_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, globals_newindex);
    lua_setfield(L, -2, "__newindex");
    lua_setmetatable(L, -2);
    lua_pop(L, 1);
    // The embedded library.
    if (luaL_loadbufferx(L, (const char *)gs_lua_lib_lua, sizeof gs_lua_lib_lua, "=gs_lua_lib", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, 0) != LUA_OK) {
        fprintf(stderr, "gs_lua: the embedded library failed: %s\n", lua_tostring(L, -1));
        lua_close(L);
        return NULL;
    }
    lua_sethook(L, count_hook, LUA_MASKCOUNT, 1000);
    return L;
}

static lua_State *state(void) {
    if (!s_L)
        s_L = make_state();
    return s_L;
}

void gs_lua_shutdown(void) {
    if (s_L) {
        lua_close(s_L);
        s_L = NULL;
    }
    while (s_ndirs > 0)
        pop_dir();
}

void gs_lua_var_set(const char *name, const char *value) {
    lua_State *L = state();
    if (!L)
        return;
    lua_getglobal(L, "vars");
    lua_pushstring(L, value ? value : "");
    lua_setfield(L, -2, name);
    lua_pop(L, 1);
}

// --- Runners ------------------------------------------------------------------------

// Finish a top-level call: 0 ended, 1 quit, a negative errno failed (reported).
static int finish_call(lua_State *L, int rc) {
    if (rc == LUA_OK)
        return 0;
    lua_rawgetp(L, LUA_REGISTRYINDEX, &K_QUIT);
    bool quit = lua_rawequal(L, -1, -2);
    lua_pop(L, 1);
    if (quit) {
        lua_pop(L, 1);
        return 1;
    }
    report_error(L);
    return -EINVAL;
}

int gs_lua_run_file(const char *path) {
    lua_State *L = state();
    if (!L)
        return -EINVAL;
    int base = lua_gettop(L);
    lua_pushcfunction(L, msgh);
    if (luaL_loadfilex(L, path, "t") != LUA_OK) {
        report_error(L);
        lua_settop(L, base);
        return -EINVAL;
    }
    if (!push_dir(path)) {
        lua_settop(L, base);
        return -EINVAL;
    }
    int rc = lua_pcall(L, 0, 0, base + 1);
    pop_dir();
    int r = finish_call(L, rc);
    lua_settop(L, base);
    return r;
}

int gs_lua_run_source(const char *src) {
    lua_State *L = state();
    if (!L)
        return -EINVAL;
    int base = lua_gettop(L);
    lua_pushcfunction(L, msgh);
    if (luaL_loadbufferx(L, src, strlen(src), "=stdin", "t") != LUA_OK) {
        report_error(L);
        lua_settop(L, base);
        return -EINVAL;
    }
    int rc = lua_pcall(L, 0, LUA_MULTRET, base + 1);
    int r = finish_call(L, rc);
    lua_settop(L, base);
    return r;
}

// --- Job tasks (job.h's glue) ------------------------------------------------------
//
// A job's task is a coroutine running the entry below on the job's source.
// job_layer_service steps it: lua_resume runs it until it ends or yields --
// after a tree call the job must wait for (call_finish), or when its time
// slice is spent (count_hook).

struct job_task {
    lua_State *co;
    int ref; // the coroutine, anchored in the registry
    int ndirs; // the directory stack's depth when it began
};

static int task_entry_k(lua_State *L, int status, lua_KContext ctx) {
    (void)L;
    (void)status;
    (void)ctx;
    return 0;
}

// The task's body: the source (argument 1) run as its form (argument 2)
// says -- a terminal line (gs.shell_line, gs_lua_lib.lua), the terminal's Lua
// path (gs.shell_lua), a plain chunk, or a file.
static int task_entry(lua_State *L) {
    size_t len;
    const char *src = luaL_checklstring(L, 1, &len);
    int nargs = 1;
    switch ((job_form_t)luaL_checkinteger(L, 2)) {
    case JOB_FORM_CHUNK:
        if (luaL_loadbufferx(L, src, len, "=stdin", "t") != LUA_OK)
            return lua_error(L);
        nargs = 0;
        break;
    case JOB_FORM_FILE:
        lua_getglobal(L, "dofile"); // the library's: it can suspend, and sets the file's directory
        break;
    case JOB_FORM_LUA:
    case JOB_FORM_LINE:
    default:
        lua_getglobal(L, "gs");
        lua_getfield(L, -1, lua_tointeger(L, 2) == JOB_FORM_LUA ? "shell_lua" : "shell_line");
        lua_remove(L, -2);
        break;
    }
    if (nargs)
        lua_pushvalue(L, 1);
    lua_callk(L, nargs, 0, 0, task_entry_k);
    return 0;
}

job_task_t *job_glue_task_new(job_form_t form, const char *src) {
    lua_State *L = state();
    if (!L)
        return NULL;
    job_task_t *t = (job_task_t *)calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->co = lua_newthread(L);
    t->ref = luaL_ref(L, LUA_REGISTRYINDEX);
    t->ndirs = s_ndirs;
    lua_pushcfunction(t->co, task_entry);
    lua_pushstring(t->co, src);
    lua_pushinteger(t->co, form);
    return t;
}

// Report a dead task's error (on top of its stack): its text and the
// traceback of where it was raised.  Returns the task's rc: 0 for quit().
static int task_failed(job_task_t *t) {
    lua_State *co = t->co;
    lua_rawgetp(co, LUA_REGISTRYINDEX, &K_QUIT);
    bool quit = lua_rawequal(co, -1, -2);
    lua_pop(co, 1);
    if (quit)
        return 0;
    lua_State *L = s_L;
    lua_rawgetp(co, LUA_REGISTRYINDEX, &K_INTERRUPT);
    bool interrupted = lua_rawequal(co, -1, -2);
    lua_pop(co, 1);
    if (interrupted) {
        lua_pushstring(L, "script interrupted");
    } else {
        // The traceback helps when a file's code failed; a line typed at
        // the terminal (or the command form's own frames) reads better as
        // its message alone.
        const char *msg = luaL_tolstring(co, -1, NULL);
        luaL_traceback(L, co, msg, 0);
        if (!strstr(lua_tostring(L, -1), ".lua:")) {
            lua_pop(L, 1);
            lua_pushstring(L, msg);
        }
        lua_pop(co, 1);
    }
    report_error(L);
    return -EINVAL;
}

bool job_glue_task_step(job_task_t *t, int *rc) {
    lua_State *co = t->co;
    lua_State *prev = s_task_co;
    s_task_co = co;
    s_slice_t0 = host_time_ms();
    int nres = 0;
    int nargs = lua_status(co) == LUA_OK ? 2 : 0; // the first resume passes the source and its form
    int st = lua_resume(co, NULL, nargs, &nres);
    s_task_co = prev;
    if (st == LUA_YIELD) {
        lua_pop(co, nres);
        return false;
    }
    if (st == LUA_OK) {
        *rc = 0;
    } else {
        *rc = task_failed(t);
    }
    while (s_ndirs > t->ndirs)
        pop_dir();
    return true;
}

void job_glue_task_free(job_task_t *t) {
    if (!t)
        return;
    if (s_L) {
        lua_closethread(t->co, s_L);
        luaL_unref(s_L, LUA_REGISTRYINDEX, t->ref);
    }
    while (s_ndirs > t->ndirs)
        pop_dir();
    free(t);
}

// --- Conditions and templates (the debugger's) ----------------------------------
//
// Run on the calling thread's main Lua stack with lua_pcall: not yieldable,
// so a tree call inside one never suspends a task (job_task_call_begin is
// told it cannot), and an error is caught here.

// Call gs.<fn>(text) under pcall; leaves its results (or the error) on top.
static int call_gs(lua_State *L, const char *fn, const char *text, int nres) {
    lua_getglobal(L, "gs");
    lua_getfield(L, -1, fn);
    lua_remove(L, -2);
    lua_pushstring(L, text);
    return lua_pcall(L, 1, nres, 0);
}

value_t gs_lua_condition_check(const char *text) {
    lua_State *L = state();
    if (!L)
        return val_err("invalid breakpoint condition '%s': no script engine", text);
    int base = lua_gettop(L);
    value_t r = val_none();
    if (call_gs(L, "condition", text, 2) != LUA_OK)
        r = val_err("invalid breakpoint condition '%s': %s", text, lua_tostring(L, -1));
    else if (lua_isnil(L, -2)) {
        // "condition:1: <message>" -> the message
        const char *msg = lua_tostring(L, -1);
        const char *colon = msg ? strstr(msg, ":1: ") : NULL;
        r = val_err("invalid breakpoint condition '%s': %s", text, colon ? colon + 4 : (msg ? msg : "syntax error"));
    }
    lua_settop(L, base);
    return r;
}

value_t gs_lua_template_check(const char *text) {
    lua_State *L = state();
    if (!L)
        return val_none(); // nothing to compile it with: it reads as its text
    int base = lua_gettop(L);
    value_t r = val_none();
    if (call_gs(L, "template_check", text, 1) != LUA_OK)
        r = val_err("%s", lua_tostring(L, -1) ? lua_tostring(L, -1) : "template check failed");
    else if (lua_type(L, -1) == LUA_TSTRING)
        r = val_err("%s", lua_tostring(L, -1));
    lua_settop(L, base);
    return r;
}

bool gs_lua_condition_eval(const char *text, char *err, size_t err_cap) {
    if (err_cap)
        err[0] = '\0';
    lua_State *L = state();
    if (!L)
        return true;
    int base = lua_gettop(L);
    bool result = true, ok = false; // an error does not swallow the hit
    if (call_gs(L, "condition", text, 1) == LUA_OK && lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 1, 0) == LUA_OK) {
            lua_getglobal(L, "gs");
            lua_getfield(L, -1, "condition_true");
            lua_remove(L, -2);
            lua_insert(L, -2);
            if (lua_pcall(L, 1, 1, 0) == LUA_OK) {
                result = lua_toboolean(L, -1);
                ok = true;
            }
        }
    }
    if (!ok && err_cap) {
        // The error is on top; "condition:1: <message>" -> the message
        const char *msg = lua_gettop(L) > base && lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
        const char *at = msg ? strstr(msg, ":1: ") : NULL;
        snprintf(err, err_cap, "%s", at ? at + 4 : msg ? msg : "it could not be evaluated");
    }
    lua_settop(L, base);
    return result;
}

value_t gs_lua_expand(const char *text, int n, const char *const *names, const value_t *vals) {
    lua_State *L = state();
    if (!L)
        return val_str(text);
    int base = lua_gettop(L);
    lua_getglobal(L, "gs");
    lua_getfield(L, -1, "expand");
    lua_remove(L, -2);
    lua_pushstring(L, text);
    lua_createtable(L, 0, n);
    for (int i = 0; i < n; i++) {
        push_value_ref(L, &vals[i]);
        lua_setfield(L, -2, names[i]);
    }
    value_t r;
    if (lua_pcall(L, 2, 1, 0) == LUA_OK) {
        size_t len;
        const char *s = lua_tolstring(L, -1, &len);
        r = val_str(s ? s : "");
    } else {
        r = val_err("%s", lua_tostring(L, -1) ? lua_tostring(L, -1) : "template failed");
    }
    lua_settop(L, base);
    return r;
}

// --- The terminal's forms, for the shell's methods -----------------------------

// gs.<fn>(text) under pcall, read as a boolean (false on an error).
static bool lib_bool(const char *fn, const char *text) {
    lua_State *L = state();
    if (!L)
        return false;
    int base = lua_gettop(L);
    bool r = call_gs(L, fn, text, 1) == LUA_OK && lua_toboolean(L, -1);
    lua_settop(L, base);
    return r;
}

bool gs_lua_is_command_line(const char *text) {
    lua_State *L = state();
    if (!L)
        return false;
    int base = lua_gettop(L);
    bool r = call_gs(L, "classify", text ? text : "", 1) == LUA_OK && lua_type(L, -1) == LUA_TSTRING &&
             strcmp(lua_tostring(L, -1), "command") == 0;
    lua_settop(L, base);
    return r;
}

bool gs_lua_needs_continuation(const char *text) {
    return lib_bool("needs_continuation", text ? text : "");
}

// Call gs.<fn>(text) on the calling stack; finish_call's result
static int call_lib_line(const char *fn, const char *text) {
    lua_State *L = state();
    if (!L)
        return -EINVAL;
    int base = lua_gettop(L);
    lua_pushcfunction(L, msgh);
    lua_getglobal(L, "gs");
    lua_getfield(L, -1, fn);
    lua_remove(L, -2);
    lua_pushstring(L, text ? text : "");
    int rc = lua_pcall(L, 1, 0, base + 1);
    int r = finish_call(L, rc);
    lua_settop(L, base);
    return r;
}

int gs_lua_run_line(const char *text) {
    return call_lib_line("shell_line", text) < 0 ? -1 : 0;
}

int gs_lua_run_lua(const char *text) {
    return call_lib_line("shell_lua", text);
}

value_t gs_lua_vars(void) {
    lua_State *L = state();
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    if (L) {
        int base = lua_gettop(L);
        lua_getglobal(L, "vars");
        if (lua_istable(L, -1)) {
            lua_pushnil(L);
            while (lua_next(L, -2)) {
                if (lua_type(L, -2) == LUA_TSTRING) {
                    const char *v = luaL_tolstring(L, -1, NULL);
                    lua_pushfstring(L, "%s=%s", lua_tostring(L, -3), v);
                    val_list_push(&items, &len, &cap, val_str(lua_tostring(L, -1)));
                    lua_pop(L, 2);
                }
                lua_pop(L, 1);
            }
        }
        lua_settop(L, base);
    }
    return val_list(items, len);
}
