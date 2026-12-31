// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// object.h
// Object-model substrate: classes, members, objects, nodes, path resolution.
//
// Tests construct toy classes directly to exercise the resolver.

#ifndef GS_OBJECT_OBJECT_H
#define GS_OBJECT_OBJECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common.h"
#include "parse.h" // object_is_reserved_word, object_keyword*
#include "status.h"
#include "value.h"

#ifdef __cplusplus
extern "C" {
#endif

struct object;
struct member;
struct class_desc;

// === Method argument declaration =============================================

// Prefixed `OBJ_ARG_*` for a clear namespace on the typed object-model
// argument declarations.
#define OBJ_ARG_OPTIONAL    0x0001u // trailing optional argument
#define OBJ_ARG_REST        0x0002u // slurp all remaining arguments into a VK_LIST
#define OBJ_ARG_NONEMPTY    0x0004u // VK_STRING value must be non-NULL and non-empty
#define OBJ_ARG_STRICT_KIND 0x0008u // disable int↔uint, int→float, string→enum coercion
// OBJ_ARG_TEMPLATE — deferred-eval string slot (or a map of them: a {...}
// map literal's values): the
// command parser stores the raw, uninterpolated string body; the owning
// subsystem evaluates it later (possibly repeatedly) with extra
// bindings, e.g. logpoint messages with `$value`/`$addr`/`$size`.
#define OBJ_ARG_TEMPLATE 0x0020u
// OBJ_ARG_GROUPED — this optional argument is part of an all-or-nothing group
// that the method body checks by argument count (screen.match's exclude
// rectangles: one reference, or a reference plus all four edges, or plus all
// eight).  An optional argument with no default that a caller skips reaches
// the body as VK_NONE; a grouped one may not be skipped alone -- naming a later
// argument past it is an error -- so the grouping lives in the declaration and
// not only in an `argc != 1 && argc != 5 && argc != 9` buried in the body.
#define OBJ_ARG_GROUPED 0x0040u
// OBJ_ARG_NONE_OK — the slot also takes `none`, meaning "unset": an
// attribute such as machine.scc.a.output is a path while it is set and
// `none` while it is not, so its setter accepts `none` to clear it and its
// getter may answer `none`.  Any other kind still has to match the slot.
#define OBJ_ARG_NONE_OK 0x0080u
// OBJ_ARG_POLY — a VK_ANY argument that is intentionally
// polymorphic (a size given as a string or a count, say).  The doc lint
// (shell.lint_members) flags an untyped argument without it.
#define OBJ_ARG_POLY 0x0100u
// OBJ_ARG_OWN_PATH — a VFLAG_PATH argument whose relative values mean
// something of the method's own (recorder.start's default folder, log.set's
// file=off): node_call hands it over as given (object_set_path_resolver).
#define OBJ_ARG_OWN_PATH 0x0200u

// === Member visibility category ==============================================
//
// A three-tier visibility classification, the only content of member_t.flags
// (an attribute is read-only when it has no setter; display flags live in
// the slot's presentation_flags). Every consumer (SYSTEM tab, command
// browser) reads the category off the model so visibility cannot drift the
// way a hand-maintained allowlist did:
//   basic    — always shown in the tree; the default (0).
//   advanced — shown only with the "Advanced" toggle on.
//   internal — never shown in the tree, but fully scriptable.
#define M_CAT_BASIC    0x0000u // default — always shown
#define M_CAT_ADVANCED 0x0100u // shown only under the Advanced toggle
#define M_CAT_INTERNAL 0x0200u // never shown in UI; still scriptable
#define M_CAT_MASK     0x0300u // mask to extract the category bits

// === Method UI metadata ======================================================
//
// Flags on a method member that steer context menus and the command
// browser. They hang off the existing method descriptor; no new subsystem.
#define MM_DESTRUCTIVE 0x0001u // confirm before invoking (eject, rm, …)
#define MM_MUTATE      0x0002u // changes state (vs a pure query)
#define MM_HIDDEN      0x0004u // not surfaced in UI menus / browser
// May take long: its cost is the size of a file, not of the machine.  Most
// such methods run as an I/O job (io/io_leaf.h) -- they answer later,
// report progress and are cancellable; a few (files.identify,
// files.path_compare, files.find_media, files.partmap, files.download) are
// only marked, and answer when done.
#define MM_IO 0x0008u

// One declared parameter on a method.
//
// Two flag fields:
//   `validation_flags` change what the validator does (OBJ_ARG_*).
//   `presentation_flags` steer formatters and inspectors (VFLAG_HEX,
//      VFLAG_BIN, VFLAG_PATH) and are propagated to help text.  Of them
//      only VFLAG_PATH acts at call time: a relative path is resolved
//      (object_set_path_resolver).
typedef struct arg_decl {
    const char *name;
    // Declared kind. VK_ANY accepts a value of any kind without coercion
    // (VK_NONE is refused here by object_validate_class: it would read as
    // "takes nothing").
    value_kind_t kind;
    uint8_t width; // 1/2/4/8 for VK_INT/VK_UINT range check; 0 = unconstrained
    uint16_t validation_flags; // OBJ_ARG_* (OPTIONAL, REST, NONEMPTY, STRICT_KIND, TEMPLATE, GROUPED, NONE_OK, POLY,
                               // OWN_PATH)
    uint16_t presentation_flags; // VFLAG_HEX | VFLAG_BIN | VFLAG_PATH
    const char *const *enum_values; // NULL-terminated table for VK_ENUM
    const value_t *default_value; // optional default for OBJ_ARG_OPTIONAL slots
    const char *doc;
    // What an omitted optional argument means when that is computed rather
    // than a value (`the current PC`, `the model's`).  Shown after the doc as
    // `; omitted: <default_doc>`; an argument has this or default_value.
    const char *default_doc;
} arg_decl_t;

// True if the argument declares a default worth showing: a value other than
// none or the empty string.
bool arg_has_default(const arg_decl_t *a);

// An argument's doc as a reader sees it: its doc, then `; omitted: …` for a
// computed default.  Writes into buf (NUL-terminated, truncated).
void arg_doc_text(const arg_decl_t *a, char *buf, size_t size);

// A NULL-terminated example list for member_t.examples.
#define EXAMPLES(...) ((const char *const[]){__VA_ARGS__, NULL})

// A method's argument table and its count, counted from the table itself:
// `.method = {METHOD_ARGS(foo_args), ...}`.  A literal `.nargs` that falls
// behind the table makes the binder silently ignore the new argument.
#define METHOD_ARGS(tbl) .args = (tbl), .nargs = (int)(sizeof(tbl) / sizeof((tbl)[0]))

// A required string argument naming a VFS path.
#define ARG_PATH(arg_name, arg_doc)                                                                                    \
    {.name = (arg_name), .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = (arg_doc)}

// === Function pointer types ==================================================
//
// Attribute getters/setters and method callbacks all receive their own
// member descriptor so dispatchers shared across many members (e.g. the
// 471-entry `mac` class with one getter for every global) can recover
// per-member context from `m->user_data`.

struct member;
typedef value_t (*attr_get_fn)(struct object *self, const struct member *m);
// A setter OWNS `in`: it must value_free() it on every path, including its
// error returns (node_set frees `in` itself only when it rejects the write
// before reaching the setter).  Copy anything you need to keep — the value's
// string/bytes storage is heap memory that nothing else will release.  Scalar
// kinds carry no allocation, so a setter for those may skip the free.
typedef value_t (*attr_set_fn)(struct object *self, const struct member *m, value_t in);
typedef value_t (*method_fn)(struct object *self, const struct member *m, int argc, const value_t *argv);

// Definitions of the three callback shapes, for bodies that need not use
// every parameter: `static DEF_GETTER(cpu_attr_pc) { ... }`.  The setter's
// `in` stays a plain parameter -- the setter owns it and must free it.
#define OBJ_UNUSED     __attribute__((unused))
#define DEF_GETTER(fn) value_t fn(struct object *self OBJ_UNUSED, const struct member *m OBJ_UNUSED)
#define DEF_SETTER(fn) value_t fn(struct object *self OBJ_UNUSED, const struct member *m OBJ_UNUSED, value_t in)
#define DEF_METHOD(fn)                                                                                                 \
    value_t fn(struct object *self OBJ_UNUSED, const struct member *m OBJ_UNUSED, int argc OBJ_UNUSED,                 \
               const value_t *argv OBJ_UNUSED)
typedef struct object *(*child_get_fn)(struct object *self, int index);
typedef int (*child_next_fn)(struct object *self, int prev_index);
typedef struct object *(*child_lookup_fn)(struct object *self, const char *name);
// Keyed-collection enumeration: the live key after `prev` (NULL to start), or
// NULL at the end.  The key stays valid while its entry exists.
typedef const char *(*child_next_key_fn)(struct object *self, const char *prev);

// === Collection descriptor ===================================================
//
// How a collection hands out its entries.  By index, the ids are sparse and
// stable (new entries take max_index_ever + 1; removed ids are never reused):
// get(i) answers each index in [0, slots), NULL for a hole, or -- for ids with
// no fixed bound -- next(prev) walks the live ones (-1 to start, -1 at the
// end) and get(i) answers each.  By key, lookup(key) answers an entry and
// next_key(prev) walks the live keys; keys are short identifiers
// (object_valid_key).  A collection may be both (`appletalk.afp.volumes`,
// whose lookup maps a volume name onto its slot).
//
// A collection is the one `entries` member of its container node's class
// (OBJ_ENTRIES); the container carries the collection verbs (add, clear,
// find).  A container with nothing but its entries is made from the
// descriptor alone by object_collection_new, which reads the container
// fields below.
typedef struct collection_desc {
    const struct class_desc *entry; // class of every entry
    struct {
        child_get_fn get;
        child_next_fn next;
        int slots;
    } by_index;
    struct {
        child_lookup_fn lookup;
        child_next_key_fn next_key;
    } by_key;
    // For object_collection_new: the container class's name and doc, the
    // entries member's doc, and further container members (collection
    // verbs).
    const char *name;
    const char *doc;
    const char *entries_doc;
    const struct member *verbs;
    size_t n_verbs;
} collection_desc_t;

// === Member descriptor =======================================================

typedef enum {
    MK_ATTR = 1,
    MK_METHOD,
    MK_CHILD,
} member_kind_t;

// One member of a class. Member tables are static const; the framework
// iterates them for resolution, completion, and help. No string-search
// for attribute names happens at runtime beyond a linear scan of the
// (small) table.
typedef struct member {
    member_kind_t kind;
    const char *name;
    const char *doc;
    uint16_t flags; // M_CAT_* visibility
    // Optional display label. The path segment stays
    // `name`; the tree shows `label` when present, else `name`. NULL = use
    // the name.
    const char *label;
    // Ordering weight for a faithful, deterministic tree.
    // Lower sorts earlier; ties break on declaration order. Default 0.
    int16_t order;
    // Optional example statements (NULL-terminated), shown by help /
    // shell.usage as `e.g.  …`.
    const char *const *examples;
    union {
        struct {
            value_kind_t type;
            uint8_t width; // 1/2/4/8 for VK_INT/VK_UINT range check; 0 = unconstrained
            uint16_t validation_flags; // OBJ_ARG_NONEMPTY | OBJ_ARG_STRICT_KIND | OBJ_ARG_NONE_OK
            uint16_t presentation_flags; // VFLAG_HEX | VFLAG_BIN | VFLAG_PATH
            const char *const *enum_values; // NULL-terminated table for VK_ENUM
            attr_get_fn get;
            attr_set_fn set; // NULL → read-only
            const void *user_data; // borrowed; passed back via the `m` arg
        } attr;
        struct {
            const arg_decl_t *args;
            int nargs;
            // Declared result kind, checked by node_call in debug builds:
            //   VK_NONE — the method returns nothing (only VK_NONE/VK_ERROR).
            //   VK_ANY  — polymorphic: the kind depends on the arguments or
            //            on machine state (debug.mac.globals.read returns a
            //            uint for a 1/2/4-byte global, bytes for a wider
            //            one). Nothing is asserted about the kind.
            //   others — the result must carry exactly that kind (VK_ERROR
            //            is always allowed, as the in-band error path).
            value_kind_t result;
            method_fn fn;
            // UI metadata: MM_DESTRUCTIVE | MM_MUTATE | MM_HIDDEN | MM_IO.
            uint16_t ui_flags;
            // Short verb shown in menus ("Save image…") when distinct from
            // the method name ("export"). NULL = use the method name.
            const char *verb_label;
            // Optional one-line description of the result, for a method
            // whose result kind alone says little (VK_ANY, VK_MAP, VK_LIST).
            const char *result_doc;
        } method;
        struct {
            // A named child: its class, and lookup(self, name)→object|NULL
            // when the child is not statically attached.
            const struct class_desc *cls;
            child_lookup_fn lookup;
            // A collection's entries (the container's `entries` member):
            // the descriptor that hands them out.  A class has at most one.
            const struct collection_desc *collection;
        } child;
    };
} member_t;

// === Class descriptor ========================================================

// Static description shared by all instances of a class.
// What a class's objects do over their life in a machine.  Each operation
// takes the object's instance data; a NULL operation is one the class does
// not have.  An object whose class has `save` and `load` has a checkpoint
// block keyed by its path (checkpoint_blocks.h).
struct checkpoint;

// --- Facts and invariants across blocks --------------------------------------
//
// A class's `check` may emit facts and its life may list invariants over
// them (check_facts.h); only the types are needed here.
typedef struct check_facts check_facts_t;
typedef struct check_invariant check_invariant_t;

// An event type a class's objects register (scheduler_new_event_type), by
// name, with its saved bit: what a restore's validation checks a saved
// event against before anything is built.  `name` "*": every name (the
// class's names are its caller's, all unsaved).  A table ends with a NULL
// name.
typedef struct event_decl {
    const char *name;
    bool saved;
} event_decl_t;

typedef struct object_life {
    void (*save)(void *self, struct checkpoint *cp); // write this object's block
    void (*load)(void *self, struct checkpoint *cp); // read it over the object as built
    void (*power_on)(void *self); // a fresh machine's volatile state
    // The /RESET behaviour: what the board's reset net does to the object
    // (a family's reset calls it on the children its net reaches).
    void (*reset)(void *self);
    // Pure: whether a saved block is one `load` can read, without an object
    // -- sizes, ranges, counts, everything load would otherwise reject.  The
    // reader is positioned at the block; `params` are the object's as the
    // description builds it, `path` the block's.  It may emit facts about
    // the block into `facts` for the invariants below.  NULL: the block's
    // framing is all there is.
    bool (*check)(const void *params, struct checkpoint *cp, const char *path, check_facts_t *facts);
    // The invariants across blocks this class's objects take part in, ended
    // by an entry whose `holds` is NULL (NULL: none).  Run once per restore
    // however many objects of the class it builds.
    const check_invariant_t *invariants;
    // Whether the object has a block now: one whose block depends on what it
    // holds (a bay's image node has one only for a writable medium).  Asked
    // on save and on load alike, so a restore that built what was saved
    // reads exactly the blocks that were written.  NULL: always.
    bool (*has_block)(void *self);
} object_life_t;

// How an object of the class is built (machine_build.h): its children for its
// parameters, its own state, and the connections among its descendants.
// `cfg` is the machine under construction: its infrastructure (scheduler,
// memory map, CPU) is what a construct may reach, never another device.
struct object_emit;
struct config;
typedef struct object_build_ops {
    // Pure: the children an object of the class has for `params`, in the
    // order they are built (object_emit_child, object_emit_entry).  No
    // allocation that outlives the call, no globals, no I/O.
    void (*children)(const void *params, struct object_emit *emit);
    // The object's state from its parameters, once its children exist:
    // returns its instance data (NULL: the construct failed).  Calls no other
    // device; reaches the machine's infrastructure through `cfg`.
    void *(*construct)(struct object *self, const void *params, struct config *cfg);
    // Joins the lines and ports among the object's descendants whose lowest
    // common ancestor it is.  The only place connections are made.
    void (*connect)(struct object *self, struct config *cfg);
    // Frees what construct made (`state`) and cancels the object's own
    // events.  A device's delete also frees the node it claimed
    // (object_claim); the engine deletes any other node.
    void (*destroy)(void *state, struct config *cfg);
    // Pure, like children(): the objects the construct makes itself -- its
    // own entries and sub-nodes (a SCSI bus's device[n] bays, a floppy
    // controller's drive[n], an ADB bus node) -- named for the dry run so it
    // lists every object of the machine, as a checkpoint's index does.  The
    // engine builds none of them.  NULL: it makes none.
    void (*made)(const void *params, struct object_emit *emit);
    // How the parameters (the struct children() hands the object) are its
    // description entry's: a field table (description.h).  The build writes
    // them to the entry; a restore refuses a description whose entry differs
    // from what the object's parent gives it.  A member that points at a
    // static table of the model (a PRAM defaults table, the ROM's bytes) is in
    // no table: the model says it.  A key is never the name of a child the
    // object may lack (a slot's `card`, a companion's `adb`): parameters read
    // back as attributes where the object has no member of that name.
    // NULL: the object has no parameters.
    const struct param_field *fields;
    size_t n_fields;
    // The block of an object these operations build, where its class is one
    // several devices share and does not carry it (a sound surface, an I2C
    // bus): called with what construct returned.  NULL: the class's own.
    const struct object_life *life;
} object_build_ops_t;

// --- Class boilerplate, generated ---------------------------------------------
//
// Most device classes forward their life and build callbacks to functions
// that take the device's own pointer type; these stamp the cast-only thunks
// and tables instead of writing them out per class (memory_iface_sized.h is
// the same trade for the memory interface).  A thunk that does real work is
// still written by hand, which is what makes it stand out.

// A cast-only callback: `name(void *self)` calling `fn(type *)`, and
// `name(void *self, checkpoint_t *cp)` calling `fn(type *, cp)` -- one life
// slot a table spells out itself (its other slots do real work).
#define OBJECT_THUNK(name, type, fn)                                                                                   \
    static void name(void *self) {                                                                                     \
        fn((type *)self);                                                                                              \
    }
#define OBJECT_CP_THUNK(name, type, fn)                                                                                \
    static void name(void *self, struct checkpoint *cp) {                                                              \
        fn((type *)self, cp);                                                                                          \
    }

// The thunks `tbl`_save_ / `tbl`_load_ / `tbl`_power_on_ / `tbl`_reset_
// casting `void *self` to `type *` for `save_fn(type *, checkpoint_t *)`,
// `load_fn(...)`, `power_on_fn(type *)` and `reset_fn(type *)`.
#define OBJECT_LIFE_SAVE_THUNK(tbl, type, save_fn)    OBJECT_CP_THUNK(tbl##_save_, type, save_fn)
#define OBJECT_LIFE_LOAD_THUNK(tbl, type, load_fn)    OBJECT_CP_THUNK(tbl##_load_, type, load_fn)
#define OBJECT_LIFE_POWER_ON_THUNK(tbl, type, pwr_fn) OBJECT_THUNK(tbl##_power_on_, type, pwr_fn)
#define OBJECT_LIFE_RESET_THUNK(tbl, type, reset_fn)  OBJECT_THUNK(tbl##_reset_, type, reset_fn)

// The object_life_t `tbl` over those thunks: OBJECT_LIFE_SAVE_LOAD with save
// and load, OBJECT_LIFE adds reset, OBJECT_LIFE_POWER_ON adds power_on and
// OBJECT_LIFE_POWER_ON_RESET both.  Any further arguments are more
// initialisers of the table, for the slots whose callbacks are written out
// (`.check = x_check`, `.reset = x_reset`).
#define OBJECT_LIFE_SAVE_LOAD(tbl, type, save_fn, load_fn, ...)                                                        \
    OBJECT_LIFE_SAVE_THUNK(tbl, type, save_fn)                                                                         \
    OBJECT_LIFE_LOAD_THUNK(tbl, type, load_fn)                                                                         \
    static const object_life_t tbl = {.save = tbl##_save_, .load = tbl##_load_, ##__VA_ARGS__}
#define OBJECT_LIFE(tbl, type, save_fn, load_fn, reset_fn, ...)                                                        \
    OBJECT_LIFE_SAVE_THUNK(tbl, type, save_fn)                                                                         \
    OBJECT_LIFE_LOAD_THUNK(tbl, type, load_fn)                                                                         \
    OBJECT_LIFE_RESET_THUNK(tbl, type, reset_fn)                                                                       \
    static const object_life_t tbl = {.save = tbl##_save_, .load = tbl##_load_, .reset = tbl##_reset_, ##__VA_ARGS__}
#define OBJECT_LIFE_POWER_ON(tbl, type, save_fn, load_fn, power_on_fn, ...)                                            \
    OBJECT_LIFE_SAVE_THUNK(tbl, type, save_fn)                                                                         \
    OBJECT_LIFE_LOAD_THUNK(tbl, type, load_fn)                                                                         \
    OBJECT_LIFE_POWER_ON_THUNK(tbl, type, power_on_fn)                                                                 \
    static const object_life_t tbl = {                                                                                 \
        .save = tbl##_save_, .load = tbl##_load_, .power_on = tbl##_power_on_, ##__VA_ARGS__}
#define OBJECT_LIFE_POWER_ON_RESET(tbl, type, save_fn, load_fn, power_on_fn, reset_fn, ...)                            \
    OBJECT_LIFE_SAVE_THUNK(tbl, type, save_fn)                                                                         \
    OBJECT_LIFE_LOAD_THUNK(tbl, type, load_fn)                                                                         \
    OBJECT_LIFE_POWER_ON_THUNK(tbl, type, power_on_fn)                                                                 \
    OBJECT_LIFE_RESET_THUNK(tbl, type, reset_fn)                                                                       \
    static const object_life_t tbl = {                                                                                 \
        .save = tbl##_save_, .load = tbl##_load_, .power_on = tbl##_power_on_, .reset = tbl##_reset_, ##__VA_ARGS__}

// An object_build_ops_t.destroy named `name` that frees the state with
// `delete_fn(type *)` and needs nothing from the machine.
#define OBJECT_DESTROY_WITH(name, type, delete_fn)                                                                     \
    static void name(void *state, struct config *cfg) {                                                                \
        (void)cfg;                                                                                                     \
        delete_fn((type *)state);                                                                                      \
    }

// `.fields` and `.n_fields` of an object_build_ops_t from one field table, the
// way METHOD_ARGS fills a method's argument table.
#define PARAM_FIELDS(tbl) .fields = (tbl), .n_fields = GS_ARRAY_LEN(tbl)

// --- Emitting children (what a class's children() is handed) ----------------

// A child object named `name` of class `cls` with parameters `params` (the
// class's params_size bytes, copied).
void object_emit_child(struct object_emit *e, const char *name, const struct class_desc *cls, const void *params);

// Entry `index` of the indexed collection `collection` (scsi[0], pci_bridge[1]).
void object_emit_entry(struct object_emit *e, const char *collection, int index, const struct class_desc *cls,
                       const void *params);

// object_emit_entry built by `ops` (object_emit_with).
void object_emit_entry_with(struct object_emit *e, const char *collection, int index, const struct class_desc *cls,
                            const struct object_build_ops *ops, size_t params_size, const void *params);

// A child built by `ops` rather than its class's own: for a class several
// devices share (a sound surface, a chip node), each device builds its object.
void object_emit_with(struct object_emit *e, const char *name, const struct class_desc *cls,
                      const struct object_build_ops *ops, size_t params_size, const void *params);

// object_emit_child for a child that ends up under `place` -- a path under
// the machine node, such as "board.amic".  It is built there when that node
// exists already (the family emitted it first), else where it is emitted,
// for its family to move once its own nodes exist (machine_node_move).  The
// dry run, and with it a restore's validation and the debug consistency
// pass, name it where it ends up.  Its emitter still finds it by name
// (machine_built_child).
void object_emit_child_at(struct object_emit *e, const char *place, const char *name, const struct class_desc *cls,
                          const void *params);

// The same with `ops` (object_emit_with), and as an entry of `collection`
// under `place` (ops NULL: the class's own).
void object_emit_with_at(struct object_emit *e, const char *place, const char *name, const struct class_desc *cls,
                         const struct object_build_ops *ops, size_t params_size, const void *params);
void object_emit_entry_at(struct object_emit *e, const char *place, const char *collection, int index,
                          const struct class_desc *cls, const struct object_build_ops *ops, size_t params_size,
                          const void *params);

typedef struct class_desc {
    const char *name;
    const member_t *members;
    size_t n_members;
    void *(*instance_data)(struct object *o); // optional, for casts
    const char *doc; // one sentence describing a node of this class; NULL = none
    const object_life_t *life; // NULL: the class has no lifecycle (a view, a namespace)
    // What an object of the class is for, on any model (floppy_drive,
    // scsi_device, display, ...): the tag `find role=` matches.  NULL: none.
    const char *role;
    // What core asks of an object of the class in its role, called with the
    // object's data (NULL: nothing): for a display controller its raster
    // (display_role_ops_t, display_class.h), for a floppy controller its
    // drives (floppy_role_ops_t, floppy.h), for a keyboard-and-mouse
    // controller the host's input (host_input_ops_t, host_input.h).  The
    // methods on the object that owns the behaviour, found by its role.
    const void *role_ops;
    // How an object of the class is built, and the size of its parameter
    // struct (NULL / 0: the class is not built by the engine -- a view, a
    // namespace, or an object its owner makes).
    const object_build_ops_t *build;
    size_t params_size;
    // The event types the class's objects register, each with its saved bit
    // (event_decl_t).  A restore refuses a pending event its source's class
    // declares unsaved or does not declare (NULL: a class whose objects
    // register no event type); a debug build asserts that every type it
    // registers is in its source's table, saved bit included.
    const event_decl_t *events;
} class_desc_t;

// === Root object =============================================================
//
// The object tree has one root per process, named "emu". Unqualified
// paths resolve against it (so `cpu.pc` means `emu.cpu.pc`). The root
// is created on first access and persists for the process lifetime;
// machine setup attaches subsystem objects to it, and machine teardown
// detaches them. The root itself is never destroyed.

struct object *object_root(void);

// Free the root and any attached children. Used by tests and at
// process exit. After this returns, object_root() will lazily create
// a fresh, empty root on the next call.
void object_root_reset(void);

// Create the root with its class (the process's top-level methods), once,
// at process start before anything reads object_root().  The root's class
// is fixed from then on.
struct object *object_root_create(const class_desc_t *cls);

// === Object lifetime =========================================================

// Construct an opaque object instance. instance_data is the back-pointer
// to module-private state (cpu_t*, scsi_t*, ...) that getters/setters
// cast through cls->instance_data. name is borrowed and must outlive the
// object. Returns NULL on allocation failure.
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name);

// Detach if attached, then free. Runs the per-object destructor (if set,
// see object_set_destructor) first so a module can release the C struct
// behind instance_data. Attached children are NOT recursively freed here;
// use object_delete_tree for cascade teardown.
void object_delete(struct object *o);

// A device's node: `node`, the one the build engine made for it and handed
// to its class's construct as `self` (machine_build.h), when it has the
// device's class (it must then have no data yet); otherwise -- `node` NULL,
// or a node of another class -- a new one attached under `parent` (NULL:
// unattached).  So a device's constructor serves both
// an engine build (its construct passes `self` down) and a caller that
// builds it alone (NULL).  The node is passed, never found: nothing global
// says which node a running construct may take.
struct object *object_claim(struct object *node, const class_desc_t *cls, void *instance_data, const char *name,
                            struct object *parent);

// Whether a device's constructor claimed `o` (object_claim): the engine's
// test of who frees the node (a device's delete frees the node it claimed).
bool object_claimed(const struct object *o);

// The engine's setters (machine_build.c): an object built before its state exists
// gets its instance data once its class's construct has made it; its
// parameters are a copy it owns; its name, a copy it owns.
void object_set_data(struct object *o, void *instance_data);
void object_set_params(struct object *o, const void *params, size_t size);
const void *object_params(const struct object *o);
void object_set_owned_name(struct object *o, const char *name);

// --- Construction parameters, as attributes ----------------------------------
//
// An object's construction parameters are its entry in the machine's
// description (description.h), and they read back as read-only attributes
// of the object: `machine.ram_kb`, `<bay>.image.writable`.  A name the
// object's class already has as a member, or as a child, is the member's;
// the parameter of that name is still in `meta.params`.  The provider is the
// system's (it knows the running machine's description); NULL: none.
typedef const value_t *(*object_params_provider_fn)(struct object *o);
void object_set_params_provider(object_params_provider_fn fn);
// The object's parameters: a VK_MAP (borrowed until the description next
// changes), or NULL when it has no entry.
const value_t *object_described_params(struct object *o);

// Cascade-delete: free `o` and its entire owned subtree in post-order
// (deepest children first, then `o`). "Owned" means the attached-child
// (object_attach) edges, which form the spanning tree and the canonical
// path. A reference to another object is an attribute's value, not an
// edge, so it is never followed. Collection entries
// are likewise not attached, so they are not freed here — their owning
// module (or its object_cache) frees them. Each object's destructor (object_set_destructor)
// runs before its wrapper memory is freed.
void object_delete_tree(struct object *o);

// Tear down a node you own and clear the pointer you keep it in:
// object_delete_tree(*slot), then *slot = NULL; a no-op on NULL.  The
// cascade takes its attached children, so destroy a child whose pointer is
// stored elsewhere before its parent (or clear that pointer too).
void object_destroy(struct object **slot);

// Per-object destructor, run by object_delete / object_delete_tree just
// before the wrapper memory is freed (after invalidators fire and the meta
// node is released). The substrate always frees the object wrapper itself;
// the destructor only frees the module state behind instance_data (the
// cpu_t/scsi_t/image_t the wrapper points at) and any unattached
// collection-item wrappers the module owns. Default NULL (no-op), so
// existing callers that free their own structs are unaffected.
typedef void (*object_dtor_fn)(struct object *o);
void object_set_destructor(struct object *o, object_dtor_fn dtor);

// Tree topology. Both object_attach and object_detach are O(1).
// object_attach asserts that child is not already attached elsewhere.
// Named statically-attached children are looked up by walking the
// attached list; collection entries are handed out by the collection
// descriptor instead.
void object_attach(struct object *parent, struct object *child);

// A counter every change to the tree's shape bumps (attach, detach, delete,
// a class, name or logical-parent change): a cache of lookups over the tree
// is valid while it reads the same.
uint64_t object_tree_generation(void);

// Say that `o`'s parent does not own it: something else deletes it, and a
// delete of the parent's subtree only detaches it (a node moved under
// another device's, a companion's bus under the companion).
void object_set_owned_elsewhere(struct object *o);
bool object_owned_elsewhere(const struct object *o);

// Rename an object (the name is borrowed, as object_new's).
void object_set_name(struct object *o, const char *name);

// Give an object being built the class that says which chip it is (a shared
// model's node, once its board has said).  Only while the machine is being
// built: nothing may hold the node yet.
void object_set_class(struct object *o, const class_desc_t *cls);

void object_detach(struct object *child);

// Borrowed accessors.
const class_desc_t *object_class(const struct object *o);
const char *object_name(const struct object *o);
void *object_data(struct object *o);
struct object *object_parent(struct object *o);

// === Logical parents =========================================================
//
// Objects handed out by a child callback -- collection entries (get/lookup)
// and lookup-backed named children such as drive[n].image -- are never
// attached, so they have no parent and, without this, no path.  Their
// creator registers the node whose member produces them: a non-owning
// back-link (not added to the parent's child list, not cascade-deleted),
// cleared automatically if the parent is freed first.  Exactly one of
// `name` (a named lookup child), `index >= 0` (an indexed entry) or `key` (a
// keyed entry) is given; `name` and `key` are copied.  The path is then
// `<parent>.<name>`, `<parent>[<index>]` or `<parent>["<key>"]`.  Passing a
// NULL parent clears the link.
void object_set_logical_parent(struct object *obj, struct object *parent, const char *name, int index, const char *key);
struct object *object_logical_parent(struct object *o); // NULL when none
const char *object_logical_name(struct object *o); // named-child segment, or NULL
int object_logical_index(struct object *o); // entry index, or -1
const char *object_logical_key(struct object *o); // entry key, or NULL

// The logger's per-object state (log.h, log_context.c): two words, the
// object's source id and the epoch it was given in; and the instance
// filter's mark (log.filter): the filter generation the object was marked
// in, so clearing the filter (a new generation) unmarks every object at once.
uint32_t *object_log_slot(struct object *o);
uint32_t object_log_mark(const struct object *o);
void object_set_log_mark(struct object *o, uint32_t generation);

// Room for any canonical path (object_compute_path truncates past it).
#define OBJ_PATH_MAX 512

// Compute the dotted path of `obj` (e.g. `"machine.cpu"`,
// `"machine.cpu.meta"`, `"machine.floppy.drive[0]"`). The root produces an
// empty string. Meta nodes recurse into their inspected target and append
// `.meta`. Output is NUL-terminated and truncated to `buf_size - 1`.
void object_compute_path(struct object *obj, char *buf, size_t buf_size);

// Keys of keyed collections are short identifiers: [A-Za-z0-9_.-]{1,63}.
#define OBJ_KEY_MAX 63
bool object_valid_key(const char *key);

// === Collections =============================================================

// A container's `entries` member over collection descriptor `coll`.
#define OBJ_ENTRIES(coll, doc_text)                                                                                    \
    {                                                                                                                  \
        .kind = MK_CHILD, .name = "entries", .doc = (doc_text), .child = {.collection = (coll) }                       \
    }

// True if `m` is a collection's entries member.
static inline bool member_is_collection(const member_t *m) {
    return m && m->kind == MK_CHILD && m->child.collection;
}

// The collection member of a class (its one `entries` member), or NULL: what
// makes a node a collection container.
const member_t *class_collection(const class_desc_t *cls);

// A container node over `coll` with no class of its own: object_new of a
// class built once per descriptor from its container fields (name, doc,
// entries_doc, verbs).
struct object *object_collection_new(const collection_desc_t *coll, void *data, const char *name);

// Entry `index` / `key` of collection member `m` on `self`, or NULL.  An entry
// handed out without a logical parent is given `self` as one.
struct object *object_entry_at(struct object *self, const member_t *m, int index);
struct object *object_entry_by_key(struct object *self, const member_t *m, const char *key);

// The object named child member `m` stands for right now: its lookup (given a
// logical parent as above), else the attached child of that name; or NULL.
struct object *object_named_child(struct object *self, const member_t *m);

// What object_child_next returns when before the first child, and past the last.
#define OBJECT_CHILD_NONE (-1)

// The next live index after `prev` (OBJECT_CHILD_NONE to start), or OBJECT_CHILD_NONE: the collection's
// next(), or a walk of get() over its slots.
int object_child_next(struct object *self, const member_t *m, int prev);

// The next live key after `prev` (NULL to start), or NULL.
const char *object_child_next_key(struct object *self, const member_t *m, const char *prev);

// Live entries of collection member `m`: its indices, or for a collection
// that is keyed only, its keys.
uint32_t object_collection_count(struct object *self, const member_t *m);

// === Entry caches ============================================================
//
// The entry objects of one collection, made on first use and found again by
// index or key.  Each is an object_new of the cache's class and name over the
// `data` given when it is made, with the container (object_cache_set_parent,
// before or after) as its logical parent; the cache owns them.  A collection
// whose records come and go frees the entries of dead ones with
// object_cache_sweep; object_cache_clear frees them all, with any subtree
// attached to them.
typedef struct object_cache {
    const class_desc_t *cls; // entry class
    const char *name; // entry object name (borrowed), may be NULL
    struct object *parent; // the container; cleared if it is freed first
    struct object_cache_slot *slots; // heap: one per entry made
    int n, cap;
} object_cache_t;

#define OBJECT_CACHE(entry_cls, entry_name) {.cls = (entry_cls), .name = (entry_name)}

struct object *object_cache_at(object_cache_t *c, int index, void *data); // find or make
struct object *object_cache_key(object_cache_t *c, const char *key, void *data); // find or make
struct object *object_cache_find(const object_cache_t *c, int index); // NULL when not made
void object_cache_set_parent(object_cache_t *c, struct object *parent);
// Free every entry for which live(entry, ud) is false.
void object_cache_sweep(object_cache_t *c, bool (*live)(struct object *entry, void *ud), void *ud);
void object_cache_clear(object_cache_t *c);

// The index an entry was made at by its cache, or -1.
int object_entry_index(struct object *entry);

// === Counter blocks ==========================================================
//
// A stats object publishes a struct of uint64_t counters, one read-only
// attribute per field, each member naming its field by offset.  One getter
// serves every such block: OBJ_U64_FIELD reads the block the object's data
// points to (object_new(cls, block, name)); OBJ_U64_FIELD_WITH takes a getter
// of its own, for a block that moves -- which returns obj_u64_at(block, m).
value_t obj_u64_at(const void *block, const member_t *m);
value_t obj_u64_field_get(struct object *self, const member_t *m);

#define OBJ_U64_FIELD_WITH(block_type, field, doc_text, getter)                                                        \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #field, .doc = doc_text, .attr = {                                                    \
            .type = VK_UINT,                                                                                           \
            .width = 8,                                                                                                \
            .get = getter,                                                                                             \
            .user_data = (const void *)(uintptr_t)offsetof(block_type, field)                                          \
        }                                                                                                              \
    }
#define OBJ_U64_FIELD(block_type, field, doc_text) OBJ_U64_FIELD_WITH(block_type, field, doc_text, obj_u64_field_get)

// The offset of an unsigned `w`-byte field, checked at compile time: its
// width, and that it is unsigned (a bool or an unsigned integer), since the
// getters read it zero-extended.  OBJ_FIELD_OFFSET_SIGNED is the same for a
// signed field, which OBJ_INT_GET reads sign-extended.
#define OBJ_FIELD_CHECK_(block_type, field, w, is_signed)                                                              \
    (0 *                                                                                                               \
     sizeof(                                                                                                           \
         char[(sizeof(((block_type *)0)->field) == (w) &&                                                              \
               (((__typeof__(((block_type *)0)->field))-1 > (__typeof__(((block_type *)0)->field))0) != (is_signed)))  \
                  ? 1                                                                                                  \
                  : -1]))
#define OBJ_FIELD_OFFSET_W(block_type, field, w)                                                                       \
    (offsetof(block_type, field) + OBJ_FIELD_CHECK_(block_type, field, w, 0))
#define OBJ_FIELD_OFFSET_SIGNED(block_type, field, w)                                                                  \
    (offsetof(block_type, field) + OBJ_FIELD_CHECK_(block_type, field, w, 1))

// The same for a uint32_t field (a register file): a 4-byte VK_UINT read at
// the member's offset, 0 when the object has no block.  OBJ_U32_GET is the
// .attr fragment, for a member table that spells out its other fields;
// OBJ_U32_FIELD a whole read-only member with its presentation flags.  The
// field must be 32 bits wide (checked at compile time).
value_t obj_u32_at(const void *block, const member_t *m);
value_t obj_u32_field_get(struct object *self, const member_t *m);

#define OBJ_U32_OFFSET(block_type, field) OBJ_FIELD_OFFSET_W(block_type, field, 4)
#define OBJ_U32_GET(block_type, field)                                                                                 \
    .get = obj_u32_field_get, .user_data = (const void *)(uintptr_t)OBJ_U32_OFFSET(block_type, field)
#define OBJ_U32_FIELD(block_type, field, doc_text, pflags)                                                             \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #field, .doc = doc_text, .attr = {                                                    \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = (pflags),                                                                            \
            OBJ_U32_GET(block_type, field)                                                                             \
        }                                                                                                              \
    }

// The same .attr fragment for a 16-bit and an 8-bit field (a narrow register,
// a bool): a 2- or 1-byte VK_UINT read at the member's offset, 0 when the
// object has no block.  The width is checked at compile time.
value_t obj_u16_field_get(struct object *self, const member_t *m);
value_t obj_u8_field_get(struct object *self, const member_t *m);

#define OBJ_U16_GET(block_type, field)                                                                                 \
    .get = obj_u16_field_get, .user_data = (const void *)(uintptr_t)OBJ_FIELD_OFFSET_W(block_type, field, 2)
#define OBJ_U8_GET(block_type, field)                                                                                  \
    .get = obj_u8_field_get, .user_data = (const void *)(uintptr_t)OBJ_FIELD_OFFSET_W(block_type, field, 1)

// A `bool` (or one-byte flag) field, read as VK_BOOL, true when not zero
// (OBJ_BOOL_GET); its width is checked as 1.
value_t obj_bool_field_get(struct object *self, const member_t *m);
#define OBJ_BOOL_GET(block_type, field)                                                                                \
    .get = obj_bool_field_get, .user_data = (const void *)(uintptr_t)OBJ_FIELD_OFFSET_W(block_type, field, 1)

// The .attr fragment over a uint64_t field (a counter outside a counter
// block): an 8-byte VK_UINT, as OBJ_U64_FIELD reads one.
#define OBJ_U64_GET(block_type, field)                                                                                 \
    .get = obj_u64_field_get, .user_data = (const void *)(uintptr_t)OBJ_FIELD_OFFSET_W(block_type, field, 8)

// The .attr fragment over an `int` field (an id, a signed level): VK_INT,
// read sign-extended, 0 when the object has no block.
value_t obj_int_field_get(struct object *self, const member_t *m);
#define OBJ_INT_GET(block_type, field)                                                                                 \
    .get = obj_int_field_get, .user_data = (const void *)(uintptr_t)OBJ_FIELD_OFFSET_SIGNED(block_type, field, 4)

// Any integer field read at a value width of its own (a byte counter shown as
// a 4-byte value, a size_t as 4 bytes) or as a flag: the field's offset, width
// and signedness described once, in a descriptor the member points at.
// OBJ_UINT_GET_W reads it as VK_UINT of `w` bytes, converted as C converts it
// to uint64_t; OBJ_FLAG_GET as VK_BOOL, true when not zero.  Both read 0 when
// the object has no block.  The field must be 1, 2, 4 or 8 bytes wide.
typedef struct obj_field {
    uint32_t offset; // in the object's block
    uint8_t size; // the field's width in bytes
    uint8_t width; // the value's width (OBJ_UINT_GET_W)
    bool is_signed; // read sign-extended
} obj_field_t;
value_t obj_field_uint_get(struct object *self, const member_t *m);
value_t obj_field_flag_get(struct object *self, const member_t *m);

#define OBJ_FIELD_SIZE_(block_type, field) sizeof(((block_type *)0)->field)
#define OBJ_FIELD_DESC_(block_type, field)                                                                             \
    .offset = offsetof(block_type, field),                                                                             \
    .size = OBJ_FIELD_SIZE_(block_type, field) +                                                                       \
            0 * sizeof(char[(OBJ_FIELD_SIZE_(block_type, field) & (OBJ_FIELD_SIZE_(block_type, field) - 1)) == 0 &&    \
                                    OBJ_FIELD_SIZE_(block_type, field) <= 8                                            \
                                ? 1                                                                                    \
                                : -1]),                                                                                \
    .is_signed = !((__typeof__(((block_type *)0)->field))-1 > (__typeof__(((block_type *)0)->field))0)
#define OBJ_UINT_GET_W(block_type, field, w)                                                                           \
    .get = obj_field_uint_get, .user_data = &(const obj_field_t) {                                                     \
        OBJ_FIELD_DESC_(block_type, field), .width = (w)                                                               \
    }
#define OBJ_FLAG_GET(block_type, field)                                                                                \
    .get = obj_field_flag_get, .user_data = &(const obj_field_t) {                                                     \
        OBJ_FIELD_DESC_(block_type, field)                                                                             \
    }

// A read-only getter `fn` whose value is `expr`, an expression over `var`:
// the object's block as `const block_type *` (NULL when the object has
// none).  For a value computed from the block (a register assembled from
// its fields, a mask test); a plain field is an OBJ_*_GET fragment instead.
#define OBJ_BLOCK_GETTER(fn, block_type, var, expr)                                                                    \
    static DEF_GETTER(fn) {                                                                                            \
        const block_type *var = object_data(self);                                                                     \
        return (expr);                                                                                                 \
    }

// Whole read-only members over a 16-bit, an 8-bit and a bool field, named
// after the field, as OBJ_U32_FIELD is for a 32-bit one: the trivial getter
// a class would otherwise write out (or stamp with a macro of its own).
#define OBJ_U16_FIELD(block_type, field, doc_text, pflags)                                                             \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #field, .doc = doc_text, .attr = {                                                    \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = (pflags),                                                                            \
            OBJ_U16_GET(block_type, field)                                                                             \
        }                                                                                                              \
    }
#define OBJ_U8_FIELD(block_type, field, doc_text, pflags)                                                              \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #field, .doc = doc_text, .attr = {                                                    \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = (pflags),                                                                            \
            OBJ_U8_GET(block_type, field)                                                                              \
        }                                                                                                              \
    }
#define OBJ_BOOL_FIELD(block_type, field, doc_text)                                                                    \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #field, .doc = doc_text, .attr = {.type = VK_BOOL, OBJ_BOOL_GET(block_type, field) }  \
    }

// === Display label & ordering ================================================
//
// An object's `name` is its stable path segment (`machine`); its `label`
// is the human-facing display string ("Macintosh IIcx"). Hardware nodes
// are attached at runtime, so their label is set per-object here rather
// than on a static member. object_label falls back to the name when no
// label was set. The label string is borrowed and must outlive the object.
void object_set_label(struct object *o, const char *label);
const char *object_label(struct object *o); // label if set, else name

// Ordering weight for a deterministic SYSTEM tree. Lower sorts earlier;
// ties break on attach order. Default 0. Honoured by
// object_each_attached_ordered (and thus meta.children); display only: the
// life-cycle walks (object_power_on_tree, object_reset_tree) go in attach order.
void object_set_order(struct object *o, int order);
// The object at the tree path `path`, a collection's entry included
// ("machine.scsi.bus.device[0]"), or NULL when the path names no object.
struct object *object_at_path(const char *path);
int object_order(struct object *o);

// object_new + object_set_label (when `label` is non-NULL) + object_set_order
// + object_attach to `parent`, the block every hardware node's constructor
// spells out.  Returns the new object, or NULL (nothing attached) when the
// allocation fails.
struct object *object_attach_new(struct object *parent, const class_desc_t *cls, void *instance_data, const char *name,
                                 const char *label, int order);

// Visibility category for an attached child object. Per-
// member visibility lives in member_t.flags (M_CAT_*); attached hardware
// nodes carry it per-object here instead, since they are not declared
// members. Pass one of M_CAT_BASIC / M_CAT_ADVANCED / M_CAT_INTERNAL.
// Default M_CAT_BASIC (always shown).
void object_set_category(struct object *o, uint16_t category);
uint16_t object_category(struct object *o);

// One-sentence description of this node.  object_doc answers the object's
// own doc, else its class's, else "" -- never NULL.  The string is borrowed
// and must outlive the object.
void object_set_doc(struct object *o, const char *doc);
const char *object_doc(struct object *o);

// Domain of a root child: what the top-level node *is*.  Drives the dividers
// in the SYSTEM tab and at the command browser's root.
#define OBJ_DOMAIN_EMULATOR 0 // default
#define OBJ_DOMAIN_MACHINE  1
#define OBJ_DOMAIN_NETWORK  2
void object_set_domain(struct object *o, uint8_t domain);
uint8_t object_domain(struct object *o);
const char *object_domain_name(uint8_t domain); // "emulator" | "machine" | "network"

// Iterate this object's statically-attached children (named children
// added via object_attach). Calls fn for each. Indexed children declared
// by a collection descriptor are not visited here.
void object_each_attached(struct object *o, void (*fn)(struct object *parent, struct object *child, void *ud),
                          void *ud);

// Like object_each_attached, but visits children in ascending object_order
// (ties break on attach order), so the SYSTEM tab and meta.children render
// in a stable, meaningful sequence.
void object_each_attached_ordered(struct object *o, void (*fn)(struct object *parent, struct object *child, void *ud),
                                  void *ud);

// The names of `o`'s class members of `kind`, as a VK_LIST of VK_STRING;
// MK_CHILD also appends the attached children, in display order
// (object_each_attached_ordered).  An error on OOM, never a short list.
// The one body behind root objects()/attributes()/methods() and
// meta.children/attributes/methods.
value_t object_member_names(struct object *o, member_kind_t kind);

// Linear lookup of a member by name. Returns NULL if not found.
const member_t *class_find_member(const class_desc_t *cls, const char *name);

// === Member predicates =======================================================
//
// The one reading of each question every surface asks of a member (meta,
// usage, lint, completion).

// Read-only: an attribute with no setter.
static inline bool member_is_readonly(const member_t *m) {
    return m->kind == MK_ATTR && !m->attr.set;
}

// Shown in the basic tier: category basic, and not a hidden method.
static inline bool member_is_basic(const member_t *m) {
    return (m->flags & M_CAT_MASK) == M_CAT_BASIC && !(m->kind == MK_METHOD && (m->method.ui_flags & MM_HIDDEN));
}

// Listed on its node (help's member lists): not internal, and not a hidden
// method.
static inline bool member_is_listed(const member_t *m) {
    return (m->flags & M_CAT_MASK) != M_CAT_INTERNAL && !(m->kind == MK_METHOD && (m->method.ui_flags & MM_HIDDEN));
}

// === Tree walk ===============================================================
//
// One walk of the live tree for every tool that visits all of it (the doc
// lint): from `start`, each object once -- then its declared members, its
// named children, its collection entries and its attached children, depth
// first -- with its canonical path (as meta.path gives it; "" for the root).
typedef struct object_visitor {
    // An object reached.  `via` is the child member it was reached through
    // (NULL for the start and attached children); `basic` whether it shows
    // in the basic tier (an entry or a named child's subtree does not);
    // `first` whether it is the first object of its class the walk met.
    // Return false to skip its members and subtree.
    bool (*object)(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud);
    // A declared member of an object reached; `path` is the member's path.
    void (*member)(struct object *o, const member_t *m, const char *path, bool first, void *ud);
} object_visitor_t;

void object_walk(struct object *start, const object_visitor_t *v, void *ud);

// The lifecycle of object `o` and what it is called with (*self): its class's
// with its data unless the resolver knows better (the build engine's: the
// build operations' life of an object of a shared class, called with what its
// construct made).  NULL: none.
typedef const object_life_t *(*object_life_resolve_fn)(void *ctx, struct object *o, void **self);

// Run every object's power_on (object_life_t) over the subtree at `root`, the
// root first, then its attached children depth first in attach order (the
// build's order, not the display order of object_set_order), each object's life as
// `resolve` gives it (NULL: its class's, with its data).  A power_on writes
// only its own object's state and drives no line, so the order is not
// load-bearing.
void object_power_on_tree(struct object *root, object_life_resolve_fn resolve, void *ctx);

// Run every object's reset (object_life_t) over the subtree at `root`, in the
// same order as object_power_on_tree: the
// machine's /RESET line reaching each object on it.  A reset drives no
// output, so the order is not load-bearing.
void object_reset_tree(struct object *root, object_life_resolve_fn resolve, void *ctx);

// === Node and resolution =====================================================

// Resolution returns a node = (object, member, index). The node is the
// single entity the shell, JSON bridge, scripts, and held breakpoint
// references all carry.
typedef struct node {
    struct object *obj;
    const member_t *member; // NULL if the path resolves to an object itself
    int index; // entry index on a collection member; -1 otherwise
} node_t;

// True if the node is bound to something resolvable.
static inline bool node_valid(node_t n) {
    return n.obj != NULL;
}

// Resolve a dotted path string against `root`. The path may include
// segments of the form `name`, `[index]`, or `.index`. Returns a node
// with obj=NULL on failure. Paths only — no method calls
// (those are the shell's job to assemble); the resolver returns the
// method's member in `member` so the caller can node_call it.
node_t object_resolve(struct object *root, const char *path);

// Read / write / call by node. node_get on an MK_CHILD member returns
// VK_OBJECT pointing at the child; on MK_METHOD returns VK_ERROR (use
// node_call). node_set on a read-only attribute returns VK_ERROR.
// node_set consumes `v`: it frees the value when it rejects the write, and
// otherwise hands ownership to the attribute's setter (see attr_set_fn).
// Callers must not free `v` afterwards.
value_t node_get(node_t n);

// Read attribute `m` of `o` the one way: its getter, then the slot's
// presentation_flags (VFLAG_HEX, VFLAG_PATH, ...) merged onto the value,
// then (debug builds) the declared-type check.  node_get and every shell
// listing read through it, so a getter never sets a flag its member
// already declares.  On the calling thread (node_get marshals).
value_t object_attr_get(struct object *o, const member_t *m);
value_t node_set(node_t n, value_t v);
value_t node_call(node_t n, int argc, const value_t *argv);

// Resolves the relative path arguments (VFLAG_PATH) of every method call: the
// function returns the absolute path to call with (malloc'd), or NULL to pass
// the argument as given.  The VFS installs its own, so `cd` holds for every
// method that takes a path.
typedef char *(*object_path_resolver_fn)(const char *path);
void object_set_path_resolver(object_path_resolver_fn fn);

// === Named-argument binder ===================================================

// One named argument: a declared-slot name plus its value.
typedef struct {
    const char *name; // borrowed from the caller
    value_t value; // owned by the caller (binder aliases, never copies)
} named_arg_t;

// Most arguments one validated method call takes, declared slots and a rest
// tail together: node_call validates into a stack scratch array of this many
// value_t, and a call passing more is refused with an error. Raise with care
// -- every node_call frame carries the array.
#define OBJ_VALIDATE_MAX_ARGS 16

// Maximum total bound arguments (the validator's scratch capacity).
#define OBJ_BIND_MAX_ARGS OBJ_VALIDATE_MAX_ARGS

// Bind a (positional list, named list) pair against a method's declared
// args[] table, producing the purely positional argv that node_call /
// node_validate_args consume. Rules:
// positionals fill slots left to right; named args target declared fixed
// slots by name in any order; duplicates and unknown names are errors;
// OBJ_ARG_REST slots are positional-tail only. Unfilled interior slots are
// emitted as VK_NONE holes, which the validator treats exactly like missing
// trailing arguments (default-fill, or "missing argument" error).
//
// out_argv must have capacity OBJ_BIND_MAX_ARGS. Bound values alias the
// caller's pos_argv/named values (holes own nothing), so the caller frees
// its originals as usual and must not free out_argv slots. Returns VK_NONE
// on success, VK_ERROR on a binding error.
value_t node_bind_args(node_t n, int pos_argc, const value_t *pos_argv, int named_n, const named_arg_t *named,
                       value_t *out_argv, int *out_argc);

// Call the method at `n` with positional and named arguments: binds when
// `named` is given (refusing more than OBJ_BIND_MAX_ARGS named ones), then
// node_call; a NULL `named` is a plain node_call.  The arguments stay the caller's, as with node_bind_args.
value_t node_call_named(node_t n, int argc, const value_t *argv, int named_n, const named_arg_t *named);

// Single-segment descent. Used by the resolver and by the completer.
node_t node_child(node_t n, const char *segment);

// The same descent for an integer segment the caller already holds
// (`devices[N]`, `bucket.N`), without a round trip through text. An index
// outside the int range resolves to an invalid node.
node_t node_child_index(node_t n, int64_t index);

// Key descent into a collection: `volumes["Shared"]`. Routed to the
// collection's by_key lookup, which maps a stable name onto whatever entry
// currently holds it. Returns an invalid node when the collection has no
// lookup or the key is unknown.
node_t node_child_key(node_t n, const char *key);

// === Reserved-word check =====================================================

// The reserved-word and keyword queries (object_is_reserved_word,
// object_keyword*) live with the lexical layer: parse.h.

// Validate a candidate member/alias name: STATUS_OK if acceptable, else
// STATUS_E_INVAL with a diagnostic in err_buf (may be NULL).
status_t object_validate_name(const char *name, char *err_buf, size_t err_size);

// === Per-object invalidation hooks ==========================================
//
// Hot-path consumers that hold a pre-resolved node_t (held
// breakpoint conditions, watch paths, …) need to be told when "their"
// node has gone away. The framework lets each object carry a small list
// of weak-reference callbacks; the entry's owner fires them on remove
// (via object_fire_invalidators) and listeners null their cached node.
//
// Invariants:
//  - register/unregister are O(N_listeners). N is small (≤ tens) in
//    practice, so a linear scan is fine.
//  - object_fire_invalidators runs every registered callback once, in
//    registration order, then clears the list. Idempotent on subsequent
//    calls (the list is empty after the first fire).
//  - object_delete fires invalidators automatically, then frees the
//    object — listeners may still be alive, but their cached node_t is
//    now invalid. The framework gives them the chance to react.
//
// The (cb, ud) pair identifies a listener for unregister; matching is
// done by exact pointer equality on both fields.

typedef void (*node_invalidate_fn)(void *ud);

void object_register_invalidator(struct object *o, node_invalidate_fn cb, void *ud);
void object_unregister_invalidator(struct object *o, node_invalidate_fn cb, void *ud);
void object_fire_invalidators(struct object *o);

// Verify class definition at registration time: every member name must
// be a valid identifier, must not collide with a reserved word, and
// must be unique within the class. STATUS_OK on success; on failure
// STATUS_E_INVAL with a one-line message in err_buf (may be NULL).
status_t object_validate_class(const class_desc_t *cls, char *err_buf, size_t err_size);

// Documentation gaps a member declares, beside the hard errors above: a
// basic-tier method argument with no doc, an untyped (VK_ANY)
// argument without OBJ_ARG_POLY, a VK_ANY result without result_doc.  Calls
// report once per gap; `a` is the argument, or NULL for a member rule.
typedef void (*object_doc_gap_fn)(const member_t *m, const arg_decl_t *a, const char *rule, void *ud);
void object_member_doc_gaps(const member_t *m, object_doc_gap_fn report, void *ud);

// === Meta-attribute slot ====================================================
//
// Each object carries an opaque pointer to its lazily-created `Meta`
// node (see meta.c). The slot accessors are the only path through
// which meta.c reads/writes the field without making struct object's
// layout public.
struct object *object_get_meta(struct object *o);
void object_set_meta(struct object *o, struct object *meta);

#ifdef __cplusplus
}
#endif

#endif // GS_OBJECT_OBJECT_H
