// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Unit tests for the Lua bridge (src/core/lua/gs_lua.c): a probe class
// attached to the root, read, written and called from Lua chunks; the value
// round trips both ways; named arguments; errors raised and caught; the
// globals rule; vars; the embedded library.

#include "gs_lua.h"
#include "object.h"
#include "shell_corpus.h"
#include "test_assert.h"
#include "value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- The probe class -----------------------------------------------------------

typedef struct {
    int64_t n;
    char last_str[64]; // what set_s stored
    size_t last_list_len; // what echo_list received
} probe_t;

static probe_t g_probe;

static DEF_GETTER(probe_get_n) {
    return val_int(((probe_t *)object_data(self))->n);
}

static DEF_SETTER(probe_set_n) {
    probe_t *p = (probe_t *)object_data(self);
    bool ok;
    int64_t v = val_as_i64(&in, &ok);
    value_free(&in);
    if (!ok)
        return val_err("n: not a number");
    p->n = v;
    return val_none();
}

static DEF_GETTER(probe_get_s) {
    return val_str("hello");
}

static DEF_SETTER(probe_set_s) {
    probe_t *p = (probe_t *)object_data(self);
    snprintf(p->last_str, sizeof p->last_str, "%s", in.s ? in.s : "");
    value_free(&in);
    return val_none();
}

static DEF_GETTER(probe_get_items) {
    value_t *items = (value_t *)calloc(3, sizeof(value_t));
    items[0] = val_int(10);
    items[1] = val_none();
    items[2] = val_str("x");
    return val_list(items, 3);
}

static DEF_GETTER(probe_get_m) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "b", val_int(2));
    val_map_put(b, "a", val_int(1));
    return val_map_finish(b);
}

// Objects a test attaches, deletes and attaches again under the probe
static struct object *g_parts[2];
static int64_t g_part_ids[2];

static DEF_GETTER(part_get_id) {
    return val_int(*(int64_t *)object_data(self));
}

static const member_t part_members[] = {
    {.kind = MK_ATTR, .name = "id", .doc = "id", .attr = {.type = VK_INT, .get = part_get_id}},
};

static const class_desc_t part_class = {
    .name = "Part",
    .members = part_members,
    .n_members = sizeof(part_members) / sizeof(part_members[0]),
    .doc = "a part that comes and goes",
};

// parts: a list holding the parts' objects
static DEF_GETTER(probe_get_parts) {
    value_t *items = (value_t *)calloc(2, sizeof(value_t));
    size_t n = 0;
    for (int i = 0; i < 2; i++)
        if (g_parts[i])
            items[n++] = val_obj(g_parts[i]);
    return val_list(items, n);
}

// make_parts(id): the machine.boot of these tests -- deletes the parts and
// attaches new ones, whose ids are id and id + 1
static DEF_METHOD(probe_make_parts) {
    (void)self;
    (void)argc;
    static const char *const names[2] = {"part0", "part1"};
    for (int i = 0; i < 2; i++) {
        if (g_parts[i])
            object_delete(g_parts[i]);
        g_parts[i] = NULL;
    }
    for (int i = 0; argv[0].i >= 0 && i < 2; i++) {
        g_part_ids[i] = argv[0].i + i;
        g_parts[i] = object_new(&part_class, &g_part_ids[i], names[i]);
        object_attach(object_root(), g_parts[i]);
    }
    return val_none();
}

static const arg_decl_t probe_make_parts_args[] = {
    {.name = "id", .kind = VK_INT, .doc = "the first id; negative attaches none"},
};

static const char *const probe_enum[] = {"one", "two", NULL};

static DEF_GETTER(probe_get_e) {
    return val_enum(1, probe_enum, 2);
}

static DEF_GETTER(probe_get_bytes) {
    return val_bytes("\x01\x00\x02", 3);
}

static const value_t probe_scale_default = {.kind = VK_INT, .i = 1};

static const arg_decl_t probe_add_args[] = {
    {.name = "a", .kind = VK_INT, .doc = "a"},
    {.name = "b", .kind = VK_INT, .doc = "b"},
    {.name = "scale",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &probe_scale_default,
     .doc = "scale"},
};

// add(a, b, scale=1) -> (a + b) * scale
static DEF_METHOD(probe_add) {
    (void)argc;
    return val_int((argv[0].i + argv[1].i) * argv[2].i);
}

static DEF_METHOD(probe_fail) {
    return val_err("boom");
}

static const arg_decl_t probe_list_args[] = {
    {.name = "l", .kind = VK_LIST, .doc = "a list"},
};

// echo_list(l) -> its length; remembers it.
static DEF_METHOD(probe_echo_list) {
    (void)argc;
    ((probe_t *)object_data(self))->last_list_len = argv[0].list.len;
    return val_int((int64_t)argv[0].list.len);
}

static const arg_decl_t probe_map_args[] = {
    {.name = "m", .kind = VK_MAP, .doc = "a map"},
};

// map_keys(m) -> the keys in order, joined with commas.
static DEF_METHOD(probe_map_keys) {
    (void)argc;
    char buf[256] = {0};
    for (size_t i = 0; i < argv[0].map.len; i++) {
        if (i)
            strncat(buf, ",", sizeof buf - strlen(buf) - 1);
        strncat(buf, argv[0].map.entries[i].key, sizeof buf - strlen(buf) - 1);
    }
    return val_str(buf);
}

static const arg_decl_t probe_any_args[] = {
    {.name = "v", .kind = VK_ANY, .doc = "any value"},
};

// The kind of the last value `kind` received, and its text when a string
static char g_kind[16];
static char g_kind_text[64];

// kind(v): remembers what the runner passed
static DEF_METHOD(probe_kind) {
    (void)self;
    (void)argc;
    snprintf(g_kind, sizeof g_kind, "%s", value_kind_name(argv[0].kind));
    snprintf(g_kind_text, sizeof g_kind_text, "%s", argv[0].kind == VK_STRING ? argv[0].s : "");
    return val_none();
}

static const member_t probe_members[] = {
    {.kind = MK_ATTR,   .name = "n",     .doc = "n",     .attr = {.type = VK_INT, .get = probe_get_n, .set = probe_set_n}   },
    {.kind = MK_ATTR,   .name = "s",     .doc = "s",     .attr = {.type = VK_STRING, .get = probe_get_s, .set = probe_set_s}},
    {.kind = MK_ATTR,   .name = "items", .doc = "items", .attr = {.type = VK_LIST, .get = probe_get_items}                  },
    {.kind = MK_ATTR,   .name = "m",     .doc = "m",     .attr = {.type = VK_MAP, .get = probe_get_m}                       },
    {.kind = MK_ATTR,
     .name = "e",
     .doc = "e",
     .attr = {.type = VK_ENUM, .enum_values = probe_enum, .get = probe_get_e}                                               },
    {.kind = MK_ATTR,   .name = "raw",   .doc = "raw",   .attr = {.type = VK_BYTES, .get = probe_get_bytes}                 },
    {.kind = MK_METHOD,
     .name = "add",
     .doc = "add",
     .method = {.args = probe_add_args, .nargs = 3, .result = VK_INT, .fn = probe_add}                                      },
    {.kind = MK_ATTR,   .name = "parts", .doc = "parts", .attr = {.type = VK_LIST, .get = probe_get_parts}                  },
    {.kind = MK_METHOD,
     .name = "make_parts",
     .doc = "make_parts",
     .method = {.args = probe_make_parts_args, .nargs = 1, .result = VK_NONE, .fn = probe_make_parts}                       },
    {.kind = MK_METHOD, .name = "fail",  .doc = "fail",  .method = {.result = VK_NONE, .fn = probe_fail}                    },
    {.kind = MK_METHOD,
     .name = "echo_list",
     .doc = "echo_list",
     .method = {.args = probe_list_args, .nargs = 1, .result = VK_INT, .fn = probe_echo_list}                               },
    {.kind = MK_METHOD,
     .name = "map_keys",
     .doc = "map_keys",
     .method = {.args = probe_map_args, .nargs = 1, .result = VK_STRING, .fn = probe_map_keys}                              },
    {.kind = MK_METHOD,
     .name = "kind",
     .doc = "kind",
     .method = {.args = probe_any_args, .nargs = 1, .result = VK_NONE, .fn = probe_kind}                                    },
};

static const class_desc_t probe_class = {
    .name = "Probe",
    .members = probe_members,
    .n_members = sizeof(probe_members) / sizeof(probe_members[0]),
    .doc = "the bridge's probe",
};

static void install_probe(void) {
    static bool installed;
    if (installed)
        return;
    installed = true;
    object_attach(object_root(), object_new(&probe_class, &g_probe, "probe"));
}

// Run a chunk; 0 ended, 1 quit, a negative errno failed.
static int run(const char *src) {
    install_probe();
    return gs_lua_run_source(src);
}

// --- Tests -------------------------------------------------------------------------

TEST(test_read_and_write_attribute) {
    g_probe.n = 41;
    ASSERT_EQ_INT(0, run("assert(probe.n == 41); probe.n = probe.n + 1"));
    ASSERT_EQ_INT(42, (int)g_probe.n);
    ASSERT_EQ_INT(0, run("probe.s = 'stored'"));
    ASSERT_TRUE(strcmp(g_probe.last_str, "stored") == 0);
}

TEST(test_string_enum_bytes) {
    ASSERT_EQ_INT(0, run("assert(probe.s == 'hello'); assert(probe.e == 'two'); assert(probe.raw == '\\1\\0\\2')"));
}

TEST(test_list_is_one_based_with_none_sentinel) {
    ASSERT_EQ_INT(0, run("local l = probe.items; assert(#l == 3); assert(l[1] == 10); "
                         "assert(gs.is_none(l[2])); assert(l[3] == 'x')"));
}

TEST(test_map_keeps_insertion_order) {
    ASSERT_EQ_INT(0, run("local ks = {} for k, v in pairs(probe.m) do ks[#ks + 1] = k .. '=' .. v end "
                         "assert(table.concat(ks, ',') == 'b=2,a=1', table.concat(ks, ','))"));
    // ...and carries it back to the tree: a tree map is a value, not named
    // arguments, and so is a table gs.map tags.
    ASSERT_EQ_INT(0, run("assert(probe.map_keys(probe.m) == 'b,a')"));
    ASSERT_EQ_INT(0, run("assert(probe.map_keys(gs.map{only = 1}) == 'only')"));
}

TEST(test_call_positional_and_named) {
    ASSERT_EQ_INT(0, run("assert(probe.add(2, 3) == 5)"));
    ASSERT_EQ_INT(0, run("assert(probe.add(2, 3, {scale = 10}) == 50)"));
    ASSERT_EQ_INT(0, run("assert(probe.add{a = 1, b = 2, scale = 3} == 9)"));
    // A missing required argument is the validator's error, raised.
    ASSERT_EQ_INT(0, run("assert(not gs.ok(function() return probe.add(1) end))"));
}

TEST(test_list_argument) {
    ASSERT_EQ_INT(0, run("assert(probe.echo_list({1, 2, 3}) == 3)"));
    ASSERT_EQ_INT(3, (int)g_probe.last_list_len);
    ASSERT_EQ_INT(0, run("assert(probe.echo_list({}) == 0)"));
}

TEST(test_error_is_raised_and_catchable) {
    ASSERT_EQ_INT(-EINVAL, run("probe.fail()"));
    ASSERT_EQ_INT(0, run("local ok, e = pcall(probe.fail); assert(not ok); assert(e.text == 'boom'); "
                         "assert(tostring(e) == 'boom')"));
    ASSERT_EQ_INT(0, run("assert(gs.try(function() return probe.fail() end, 'fb') == 'fb')"));
    ASSERT_EQ_INT(0,
                  run("assert(gs.try(function() return probe.fail() end, function(e) return e.text end) == 'boom')"));
    ASSERT_EQ_INT(-EINVAL, run("local x = probe.nosuch"));
    ASSERT_EQ_INT(0, run("assert(not gs.ok(function() return probe.nosuch end))"));
}

TEST(test_globals_cannot_shadow_the_tree) {
    ASSERT_EQ_INT(-EINVAL, run("probe = 1"));
    ASSERT_EQ_INT(0, run("assert(gs.is_node(probe)); assert(gs.path(probe) == 'probe')"));
    ASSERT_EQ_INT(0, run("assert(nosuchglobal == nil)"));
}

TEST(test_proxy_identity_and_tostring) {
    ASSERT_EQ_INT(0, run("local a, b = probe, gs.node('probe'); assert(a == b); assert(tostring(a) == 'probe')"));
    ASSERT_EQ_INT(0, run("assert(gs.node('probe.n') == probe.n)"));
    ASSERT_EQ_INT(0, run("assert(gs.fmt('probe.s') == 'hello')"));
}

// A script's object value is path text, so what it holds across a deletion --
// in a local, a table, a list the tree returned, a running loop, a condition
// string -- never reaches the deleted object: it names what is at the path
// now, or fails.
TEST(test_held_objects_across_deletion) {
    ASSERT_EQ_INT(0, run("probe.make_parts(10)\n"
                         "local p, t, l = part0, {deep = {part1}}, probe.parts\n"
                         "assert(p.id == 10 and t.deep[1].id == 11 and l[2].id == 11)\n"
                         "probe.make_parts(20)\n" // others of the same names
                         "assert(p.id == 20 and t.deep[1].id == 21 and l[1].id == 20)\n"
                         "probe.make_parts(-1)\n" // none
                         "for _, h in ipairs{p, t.deep[1], l[1], l[2]} do\n"
                         "  local ok, e = pcall(function() return h.id end)\n"
                         "  assert(not ok and tostring(e):find('no such path', 1, true), tostring(e))\n"
                         "end\n"
                         "probe.make_parts(30)\n"
                         "assert(p.id == 30 and l[2].id == 31)"));
    // Deleted inside a loop over them
    ASSERT_EQ_INT(0, run("local seen = {}\n"
                         "for i, h in ipairs(probe.parts) do\n"
                         "  if i == 1 then probe.make_parts(-1) end\n"
                         "  seen[i] = pcall(function() return h.id end)\n"
                         "end\n"
                         "assert(#seen == 2 and not seen[1] and not seen[2])"));
    // A condition is text, evaluated against the tree as it is
    char why[128];
    ASSERT_EQ_INT(0, run("probe.make_parts(40)"));
    ASSERT_TRUE(gs_lua_condition_eval("part0.id == 40", why, sizeof why));
    ASSERT_EQ_INT(0, run("probe.make_parts(50)"));
    ASSERT_TRUE(!gs_lua_condition_eval("part0.id == 40", why, sizeof why));
    ASSERT_TRUE(gs_lua_condition_eval("part0.id == 50", why, sizeof why));
    ASSERT_EQ_INT(0, (int)strlen(why));
    // One that fails counts as true, and says why
    ASSERT_TRUE(gs_lua_condition_eval("nosuchvar + 1 == 2", why, sizeof why));
    ASSERT_TRUE(strstr(why, "nosuchvar") != NULL);
    ASSERT_EQ_INT(0, run("probe.make_parts(-1)"));
}

TEST(test_vars_and_library) {
    gs_lua_var_set("ROW", "x");
    ASSERT_EQ_INT(0, run("assert(vars.ROW == 'x'); assert(vars.NOPE == nil); assert(vars.TMP_DIR == 'tmp')"));
    ASSERT_EQ_INT(0, run("local v = 0xab; assert(F'${v:08x}' == '000000ab'); assert(F'[${v:8X}]' == '[      AB]')"));
    ASSERT_EQ_INT(0, run("local v = 0xab; assert(F'${v:d}-${probe.s}-${#probe.items}' == '171-hello-3')"));
    ASSERT_EQ_INT(0, run("assert(#gs.bytes(0x0102, 2) == 2); assert(tostring(gs.bytes(0x0102, 2)) == '0102')"));
    ASSERT_EQ_INT(0, run("assert(gs.hex(255, 4) == '00ff'); assert(gs.contains('abc', 'b'))"));
    ASSERT_EQ_INT(0, run("assert(gs.contains({'hd', 'cd'}, 'cd')); assert(not gs.contains({'hd'}, 'h'))"));
    ASSERT_EQ_INT(0, run("assert(debug == nil or gs.is_node(debug)); assert(type(luadebug.getinfo) == 'function')"));
}

TEST(test_quit_and_interactive) {
    ASSERT_EQ_INT(1, run("quit()"));
    // A quit passes through gs.try.
    ASSERT_EQ_INT(1, run("gs.try(function() quit() end, 0)"));
    install_probe();
    ASSERT_EQ_INT(0, gs_lua_run_lua("1 + 1"));
    ASSERT_EQ_INT(0, gs_lua_run_lua("local x = 2"));
    ASSERT_EQ_INT(-EINVAL, gs_lua_run_lua("this is not lua"));
}

// gs.<name> is the embedded library lib/<name>.lua, loaded once, when first
// used; any other missing name is nil
TEST(test_library_loads_on_first_use) {
    ASSERT_EQ_INT(0, run("assert(rawget(gs, 'aevt') == nil); assert(gs.nosuch == nil); assert(gs[1] == nil)"));
    ASSERT_EQ_INT(0, run("local a = gs.aevt; assert(type(a.app) == 'function'); assert(rawget(gs, 'aevt') == a)"));
    ASSERT_EQ_INT(0, run("assert(gs._can_wait() == false); gs._yield()")); // not a job: nothing to yield to
}

// A network and a machine for gs.aevt (lib/aevt.lua), made of Lua tables: one
// Mac with a Finder.  `sent` holds the events' text; `answer` is the next
// reply, or a function of the event; an event settles once the machine has
// run `delay` cycles.
static const char *const aevt_world =
    "sent, forgotten, browses, runs, yields, delay = {}, 0, 0, 0, 0, 10\n"
    "ports = {{name = 'Finder', machine = 'mac', type = 'MACSep01', auth_required = false}}\n"
    "answer = {['----'] = {type = 'TEXT', data = 'ok'}}\n"
    "machine = {scheduler = {running = false, cycles = 0, frequency = 100}}\n"
    "function machine.scheduler.run(n) runs = runs + 1; machine.scheduler.cycles = machine.scheduler.cycles + 5 end\n"
    "appletalk = {ppc = {ports = {entries = {}}, browsing = false}, aevt = {}}\n"
    "function appletalk.ppc.browse() browses = browses + 1; appletalk.ppc.ports.entries = ports end\n"
    "function appletalk.aevt.send(port, text, opts)\n"
    "  sent[#sent + 1] = text; last = opts; last.port = port\n"
    "  local due = machine.scheduler.cycles + delay\n"
    "  local r = type(answer) == 'function' and answer(text) or answer\n"
    "  local e = {reply = r, errn = r.errn and r.errn.data or 0, error = r.why or ''}\n"
    "  function e.forget() forgotten = forgotten + 1 end\n"
    "  return setmetatable(e, {__index = function(_, k)\n"
    "    if k ~= 'state' then return nil end\n"
    "    if machine.scheduler.cycles < due then return 'sent' end\n"
    "    return r.why and 'error' or 'replied'\n"
    "  end})\n"
    "end\n"
    "function text_of(fn) fn(); return sent[#sent] end\n"
    "function refusal(fn) local ok, e = pcall(fn); assert(not ok, 'not refused'); return tostring(e), e.errn end\n";

// What gs.aevt writes for each kind of reference, and what it makes of the
// replies
TEST(test_aevt_references_and_values) {
    ASSERT_EQ_INT(0, run(aevt_world));
    // Naming sends nothing; app() browses for a port it does not know, once
    ASSERT_EQ_INT(
        0, run("f = gs.aevt.app('Finder'); gs.aevt.app('Finder'); assert(browses == 1)\n"
               "d = f.startup_disk; assert(#sent == 0)\n"
               "assert(tostring(d.items['A \"b\"'].name) == [[Finder: startup_disk.items[\"A \\\"b\\\"\"].name]])"));
    ASSERT_EQ_INT(0, run("local t = text_of(function() assert(d.name:get() == 'ok') end)\n"
                         "assert(t == [[core/getd{'----':obj{form:enum(prop), want:type(prop), seld:type(pnam), ]] ..\n"
                         "  [[from:obj{form:enum(prop), want:type(prop), seld:type(sdsk), from:null()}}}]], t)"));
    ASSERT_EQ_INT(0, run("local t = text_of(function() f.disks['a\\\\b']:open() end)\n"
                         "assert(t == [[aevt/odoc{'----':obj{form:enum(name), want:type(cdis), seld:\"a\\\\b\", ]] ..\n"
                         "  [[from:null()}}]], t)"));
    ASSERT_EQ_INT(0, run("local t = text_of(function() f.disks[-1]:get() end)\n"
                         "assert(t:find('form:enum(indx), want:type(cdis), seld:-1', 1, true), t)"));
    ASSERT_EQ_INT(0, run("answer = {['----'] = {type = 'long', data = 3}}\n"
                         "local t = text_of(function() assert(d.items.count == 3) end)\n"
                         "assert(t:find('^core/cnte{') and t:find(', kocl:type(cobj)}', 1, true), t)"));
    ASSERT_EQ_INT(0, run("local t = text_of(function() f:elements('ab c')('count'):prop('ver2'):get() end)\n"
                         "assert(t:find([[want:type('ab c'), seld:\"count\"]], 1, true), t)"));
    // Values: lists, a list of one, structures, objects, unknown bytes
    ASSERT_EQ_INT(0, run("answer = {['----'] = {type = 'list', data = {{type = 'TEXT', data = 'a'}, {type = 'true'},\n"
                         "  {type = 'null'}}}}\n"
                         "local v = d.items.every.name:get()\n"
                         "assert(v[1] == 'a' and v[2] == true and gs.is_none(v[3]) and tostring(v) == '[a, true, ]')"));
    ASSERT_EQ_INT(0, run("answer = {['----'] = {type = 'TEXT', data = 'only'}}\n"
                         "local v = d.items.every.name:get(); assert(#v == 1 and v[1] == 'only')"));
    ASSERT_EQ_INT(0, run("answer = {['----'] = {type = 'QDpt', hex = 'FFFE0248'}}\n"
                         "local v = d.position:get(); assert(v.x == 584 and v.y == -2)"));
    ASSERT_EQ_INT(0, run("answer = {['----'] = {type = 'vers', hex = '01208000000003312E32'}}\n"
                         "assert(f.version:get() == '1.2')\n"
                         "answer = {['----'] = {type = 'vers', hex = '01'}}\n"
                         "local v = f.version:get(); assert(v.type == 'vers' and v.hex == '01')"));
    ASSERT_EQ_INT(
        0,
        run("answer = {['----'] = {type = 'obj ', data = {form = {type = 'enum', data = 'name'},\n"
            "  want = {type = 'type', data = 'cfol'}, seld = {type = 'TEXT', data = 'X'}, from = {type = 'null'}}}}\n"
            "local o = d:get()\n"
            "local t = text_of(function() o:get() end)\n"
            "assert(t:find('seld:\"X\"', 1, true) and t:find('want:type(cfol)', 1, true) and\n"
            "  t:find('from:null()', 1, true), t)"));
    // set(): every kind of literal, and what there is none for
    ASSERT_EQ_INT(
        0, run("answer = {}\n"
               "local function sets(v) return (text_of(function() d.comment:set(v) end):match(', data:(.*)}$')) end\n"
               "assert(sets('50% \"q\" \\\\') == [[\"50% \\\"q\\\" \\\\\"]])\n"
               "assert(sets(7) == '7' and sets(-2.0) == '-2' and sets(true) == 'true')\n"
               "assert(sets({1, 'a'}) == '[1, \"a\"]' and sets({x = 60, y = -2}) == 'hex(QDpt, \"FFFE003C\")')\n"
               "assert(sets(f) == 'null()')\n"
               "assert(refusal(function() d.comment:set(1.5) end):find('fraction'))\n"
               "assert(refusal(function() d.comment:set(print) end):find('cannot send this function'))\n"
               "assert(refusal(function() d.comment = 'x' end):find('startup_disk.comment:set(value)', 1, true))\n"
               "assert(refusal(function() return d.nosuch end):find(\"'nosuch'\"))"));
}

// Errors say what was asked and why it failed; every outcome forgets its event
TEST(test_aevt_errors) {
    ASSERT_EQ_INT(0, run(aevt_world));
    ASSERT_EQ_INT(0,
                  run("f = gs.aevt.app('Finder')\n"
                      "answer = {errn = {type = 'long', data = -1728}}\n"
                      "local t, n = refusal(function() f.disks['Nope'].name:get() end)\n"
                      "assert(t == 'Finder: disks[\"Nope\"].name: no such object (error -1728)' and n == -1728, t)\n"
                      "answer.errs = {type = 'TEXT', data = 'the disk is asleep'}\n"
                      "assert(refusal(function() f.name:get() end):find('the disk is asleep (error -1728)', 1, true))\n"
                      "local _, e = gs.aevt.ask('Finder', 'zzzz/zzzz'); assert(e == -1728)"));
    ASSERT_EQ_INT(0, run("answer = {why = 'the session closed'}\n"
                         "assert(refusal(function() f.name:get() end) == 'Finder: the session closed')\n"
                         "assert(forgotten == #sent)"));
    ASSERT_EQ_INT(0, run("assert(refusal(function() gs.aevt.app('Nope') end):find('is it running'))\n"
                         "assert(refusal(function() gs.aevt.app('Finder', 'pm') end):find(\"on 'pm'\", 1, true))\n"
                         "ports = {}\n"
                         "appletalk.ppc.ports.entries = {}\n"
                         "assert(refusal(function() gs.aevt.app('Finder') end):find('Sharing Setup'))"));
    // The machine and the budget reach send
    ASSERT_EQ_INT(
        0, run("ports = {{name = 'Finder', machine = 'a'}, {name = 'Finder', machine = 'b'}}; answer = {}\n"
               "gs.aevt.app('Finder', 'b').name:get(); assert(last.machine == 'b' and last.port == 'Finder')\n"
               "gs.aevt.ask('Finder', 'zzzz/zzzz', {budget = 5}); assert(last.timeout == 5 and last.machine == '')"));
}

// A stopped machine is run until the reply is there; a running one is never
// started or stopped, only waited for, and refused where that cannot be done
TEST(test_aevt_waits) {
    ASSERT_EQ_INT(0, run(aevt_world));
    ASSERT_EQ_INT(0, run("f = gs.aevt.app('Finder'); runs = 0; f.name:get(); assert(runs == 2 and yields == 0)"));
    ASSERT_EQ_INT(0, run("machine.scheduler.running = true; runs = 0\n"
                         "local n = #sent\n"
                         "assert(refusal(function() f.name:get() end):find('cannot wait')); assert(#sent == n)"));
    ASSERT_EQ_INT(
        0,
        run("can, yield = gs._can_wait, gs._yield\n"
            "gs._can_wait = function() return true end\n"
            "gs._yield = function() yields = yields + 1; machine.scheduler.cycles = machine.scheduler.cycles + 1 end\n"
            "f.name:get(); assert(yields == 10 and runs == 0 and machine.scheduler.running)"));
    // Paused meanwhile: an error, except for a Mac told to shut down
    ASSERT_EQ_INT(
        0, run("gs._yield = function() machine.scheduler.running = false end\n"
               "assert(refusal(function() f.name:get() end):find('was stopped while waiting')); assert(runs == 0)\n"
               "machine.scheduler.running = true; gs.aevt.shutdown(); assert(sent[#sent] == 'fndr/shut')"));
    // A machine that is switched off runs nothing
    ASSERT_EQ_INT(0, run("gs._can_wait, gs._yield = can, yield; machine.scheduler.running = false\n"
                         "machine.scheduler.run = function() end\n"
                         "assert(refusal(function() f.name:get() end):find('switched off'))"));
}

// A table that contains itself is refused, not recursed into until the C
// stack overflows; deep but finite nesting under the cap converts
TEST(test_cyclic_table_is_refused) {
    ASSERT_EQ_INT(0, run("local t = {}; t[1] = t; local ok, e = pcall(probe.echo_list, t); assert(not ok); "
                         "assert(tostring(e):find('nested too deeply'), tostring(e))"));
    ASSERT_EQ_INT(0, run("local t = {}; t.self = t; assert(not pcall(probe.map_keys, t))"));
    ASSERT_EQ_INT(0, run("local t = {1}; for i = 1, 20 do t = {t} end; assert(probe.echo_list(t) == 1)"));
}

// A brace inside a string literal in ${...} does not close it;
// distinct templates built in a loop stay bounded by the cache cap
TEST(test_template_braces_and_cache) {
    ASSERT_EQ_INT(0, run("assert(F'a${ \"}\" }b' == 'a}b')"));
    ASSERT_EQ_INT(0, run("assert(F'x${ (\"{\"):len() }y' == 'x1y')"));
    ASSERT_EQ_INT(0, run("assert(F'${ \"a:d\" }' == 'a:d')"));
    ASSERT_EQ_INT(0, run("assert(gs.shell_template('v=${ \"}\" }')(_ENV) == 'v=}')"));
    ASSERT_EQ_INT(0, run("for i = 1, 2000 do assert(F('row ' .. i .. ': ${i}') == 'row ' .. i .. ': ' .. i) end"));
}

TEST(test_interrupt_unwinds) {
    gs_lua_interrupt();
    ASSERT_EQ_INT(-EINVAL, run("while true do end"));
    ASSERT_EQ_INT(0, run("assert(true)"));
}

// The runner reads a command line the way the one lexer splits it: the shared
// corpus (shell_corpus.h) through gs._lex and gs._args, the same comment and
// the same words
TEST(test_runner_uses_the_one_lexer) {
    for (int i = 0; i < SHELL_CORPUS_N; i++) {
        char at[16];
        snprintf(at, sizeof at, "%d", k_shell_corpus[i].comment);
        gs_lua_var_set("REST", k_shell_corpus[i].rest);
        gs_lua_var_set("WORDS", k_shell_corpus[i].words);
        gs_lua_var_set("AT", at);
        ASSERT_EQ_INT(0, run("local r = vars.REST; local lex = gs._lex('probe.add ' .. r)\n"
                             "local c = lex.comment and lex.comment - 11 or -1\n"
                             "assert(c == tonumber(vars.AT), 'comment ' .. tostring(c))\n"
                             "local body = c >= 0 and r:sub(1, c) or r\n"
                             "local w = {}\n"
                             "for _, sp in ipairs(gs._args(body)) do w[#w + 1] = body:sub(sp[1], sp[2]) end\n"
                             "assert(table.concat(w, '\\n') == vars.WORDS, table.concat(w, '|'))"));
    }
    // End to end: a map argument holding a blank is one argument; a word the
    // reader would stop inside is refused, not split
    ASSERT_EQ_INT(
        0, run("local ok, e = pcall(gs.shell_line, 'probe.map_keys m={a=1, b=\"x y\"}'); assert(ok, tostring(e))"));
    ASSERT_EQ_INT(0, run("pv = 5; assert(gs.ok(function() gs.shell_line('probe.add $pv 2') end))"));
    ASSERT_EQ_INT(0, run("pv = 5; assert(not gs.ok(function() gs.shell_line('probe.add $pv+1 2') end))"));
}

// The shared number words (shell_corpus.h) as an argument: the runner passes
// a number exactly for the words the highlighter colours as one, and the
// word's own text otherwise
TEST(test_runner_number_words) {
    for (int i = 0; i < SHELL_NUMBERS_N; i++) {
        const shell_corpus_number_t *c = &k_shell_numbers[i];
        g_kind[0] = '\0';
        gs_lua_var_set("WORD", c->word);
        ASSERT_EQ_INT(0, run("gs.shell_line('probe.kind ' .. vars.WORD)"));
        bool number = !(strcmp(g_kind, "string") == 0 && strcmp(g_kind_text, c->word) == 0);
        if (number != c->number)
            fprintf(stderr, "  word %s: kind %s, want %s\n", c->word, g_kind, c->number ? "a number" : "the text");
        ASSERT_TRUE(number == c->number);
    }
    // `$1F` is hex 0x1F; on an assignment's right-hand side too
    ASSERT_EQ_INT(0, run("gs.shell_line('probe.add $1F 1'); gs.shell_line('probe.n = 0o17'); assert(probe.n == 15)"));
    ASSERT_EQ_INT(0, run("gs.shell_line('probe.n = $1F'); assert(probe.n == 31)"));
}

int main(void) {
    RUN(test_read_and_write_attribute);
    RUN(test_string_enum_bytes);
    RUN(test_list_is_one_based_with_none_sentinel);
    RUN(test_map_keeps_insertion_order);
    RUN(test_call_positional_and_named);
    RUN(test_list_argument);
    RUN(test_error_is_raised_and_catchable);
    RUN(test_globals_cannot_shadow_the_tree);
    RUN(test_proxy_identity_and_tostring);
    RUN(test_held_objects_across_deletion);
    RUN(test_vars_and_library);
    RUN(test_quit_and_interactive);
    RUN(test_library_loads_on_first_use);
    RUN(test_aevt_references_and_values);
    RUN(test_aevt_errors);
    RUN(test_aevt_waits);
    RUN(test_cyclic_table_is_refused);
    RUN(test_template_braces_and_cache);
    RUN(test_interrupt_unwinds);
    RUN(test_runner_uses_the_one_lexer);
    RUN(test_runner_number_words);
    gs_lua_shutdown();
    return 0;
}
