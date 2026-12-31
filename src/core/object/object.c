// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// object.c
// Object-model substrate. See object.h for the contract.

#include "object.h"

#include "parse.h"

#include <assert.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_assert.h"
#include "meta.h"
#include "status.h"
#include "vbuf.h"

// === Object representation ==================================================
//
// Objects form a tree. Each object holds a pointer to its parent and the
// head of a singly-linked list of attached children, threaded via
// next_sibling. Attach is O(1) (push at head); detach is O(N) over the
// parent's child list, which is fine for the small fan-outs we expect
// (≤ tens). Indexed children are not stored here — they are produced on
// demand by the class's member descriptor callbacks.

// Listener for object_fire_invalidators. Stored as a small linked list
// off the object; size is bounded by the number of hot-path consumers
// that hold pre-resolved nodes targeting this object (≤ tens in practice).
struct invalidator {
    node_invalidate_fn cb;
    void *ud;
    struct invalidator *next;
};

struct object {
    const class_desc_t *cls;
    void *instance_data;
    const char *name;
    const char *label; // optional display label; NULL = use name
    int order; // ordering weight for the SYSTEM tree; default 0
    int attach_seq; // monotonic attach sequence; the stable tiebreak for order
    uint16_t category; // M_CAT_* visibility for attached nodes
    uint8_t domain; // OBJ_DOMAIN_* for root children
    const char *doc; // optional one-sentence doc; NULL = the class's
    object_dtor_fn dtor; // optional destructor for instance_data (default NULL)
    struct object *parent;
    struct object *first_child;
    struct object *next_sibling;
    struct invalidator *invalidators; // weak-ref callbacks for held nodes
    struct object *meta_node; // lazily-created Meta node bound to this object (see meta.c)
    struct object *lparent; // logical (non-owning) parent of a callback-backed child; NULL = none
    char *lname; // owned: named-child segment or entry key (see lkeyed)
    int lindex; // entry index, or -1
    bool lkeyed; // true: lname is a collection key, not a member name
    int entry_index; // index its object_cache made it at, or -1
    bool owned_elsewhere; // its parent does not own it: a subtree delete detaches it (object_set_owned_elsewhere)
    bool claimed; // a device's constructor took this engine-made node (object_claim)
    // Built by the engine (build.c): its parameters (a copy, owned) and its
    // name (owned), which the build's children() emitted.
    void *params;
    char *owned_name;
    // The logger's per-object state (log.h): its source id and the epoch the
    // id was given in, and the instance filter's mark (log.filter): the
    // filter generation it was marked in, 0 never
    uint32_t log_slot[2];
    uint32_t log_mark;
};

// Monotonic counter handed out at each object_attach, giving attached
// children a stable insertion order independent of the head-push storage.
// Used as the tiebreak in object_each_attached_ordered.
static int s_attach_seq = 0;
// Bumped by every change to the tree's shape (attach, detach, delete, a
// class or name change, a logical parent): object_tree_generation.
static uint64_t s_tree_gen;

uint64_t object_tree_generation(void) {
    return s_tree_gen;
}

uint32_t *object_log_slot(struct object *o) {
    return o ? o->log_slot : NULL;
}

uint32_t object_log_mark(const struct object *o) {
    return o ? o->log_mark : 0;
}

void object_set_log_mark(struct object *o, uint32_t generation) {
    if (o)
        o->log_mark = generation;
}

struct object *object_get_meta(struct object *o) {
    return o ? o->meta_node : NULL;
}

void object_set_meta(struct object *o, struct object *meta) {
    if (o)
        o->meta_node = meta;
}

// Root class until the process creates the root with its own
// (object_root_create, root.c's `emu`): namespace-only, for the unit suites
// that build a tree without the process bootstrap.  A class of its own name:
// one class name is one member set.
static const class_desc_t emu_root_class_default = {
    .name = "emu_bare",
    .members = NULL,
    .n_members = 0,
};

static struct object *s_root = NULL;

struct object *object_root(void) {
    if (!s_root)
        s_root = object_new(&emu_root_class_default, NULL, "emu");
    return s_root;
}

struct object *object_root_create(const class_desc_t *cls) {
    GS_ASSERTF(!s_root, "object_root_create: the root already exists");
    s_root = object_new(cls ? cls : &emu_root_class_default, NULL, "emu");
    return s_root;
}

void object_root_reset(void) {
    if (!s_root)
        return;
    // Detach every child first so children's parent pointers are cleared
    // before we free the root. Callers own the children themselves.
    while (s_root->first_child)
        object_detach(s_root->first_child);
    // Route through object_delete rather than freeing directly.
    //
    // object_delete runs object_fire_invalidators and the destructor hook.
    // The invalidator contract is the mechanism that makes a held node safe:
    // a holder of a VK_OBJECT registers one on whatever VK_OBJECT it holds,
    // and without the fire it keeps a `watched` pointer into freed memory and
    // is never marked stale, so the next read dereferences it.
    //
    // Blast radius is small -- tests and process exit are the callers -- but
    // it is the contract, not an optimisation, and a path that opts out of it
    // is how the next holder gets a dangling pointer.
    struct object *root = s_root;
    s_root = NULL; // clear first: the destructor must not re-enter through it
    object_delete(root);
}

#ifndef GS_FAST
// object_validate_class() is the object model's only structural check, and
// until now the only thing that ran it was root.c's stub registrar -- about a
// dozen classes.  The hundred-odd that reach the tree through object_new()
// were never checked at all.
//
// That gap is not hypothetical.  A block-scope `static const class_desc_t
// ppc_mmu_class;` in ppc.c is not a declaration of the file-scope descriptor,
// it is a second, zero-filled object that shadows it -- so machine.cpu.mmu and
// machine.cpu.fpu on every PowerPC machine came up with a NULL class name and
// no members, and nothing anywhere said a word.
//
// So validate here, where every node passes.  The result is cached per
// descriptor because validation is O(members^2) in the duplicate-name check
// and some classes (AppleTalk sessions, SCSI devices) are instantiated at
// runtime rather than once at boot.
//
// A failure prints and continues rather than refusing the object: the node
// staying absent is the quiet failure this is here to end.  Stripped entirely
// under GS_FAST -- the shipping build trusts what the debug build proved.
// The validated descriptors: an open-addressing set keyed by address,
// grown by doubling at half full.  The tree declares over 200 classes and
// collections make more at run time, so a fixed array (192 once) filled up in
// a session that boots several models, after which every object_new of an
// uncached class re-validated it (and re-printed its error).
static const class_desc_t **s_validated;
static size_t s_validated_cap, s_validated_count;

// Slot of `cls` in a table of `cap` (a power of two): its own, or the empty
// one where it would go
static size_t validated_slot(const class_desc_t **tab, size_t cap, const class_desc_t *cls) {
    size_t i = ((uintptr_t)cls >> 4) * 0x9E3779B97F4A7C15ull & (cap - 1);
    while (tab[i] && tab[i] != cls)
        i = (i + 1) & (cap - 1);
    return i;
}

// Remember `cls` as validated; quietly does nothing when memory runs out
// (the class is then validated again next time, as before)
static void validated_add(const class_desc_t *cls) {
    if (2 * (s_validated_count + 1) > s_validated_cap) {
        size_t ncap = s_validated_cap ? 2 * s_validated_cap : 512;
        const class_desc_t **ntab = (const class_desc_t **)calloc(ncap, sizeof(*ntab));
        if (!ntab)
            return;
        for (size_t i = 0; i < s_validated_cap; i++)
            if (s_validated[i])
                ntab[validated_slot(ntab, ncap, s_validated[i])] = s_validated[i];
        free(s_validated);
        s_validated = ntab;
        s_validated_cap = ncap;
    }
    s_validated[validated_slot(s_validated, s_validated_cap, cls)] = cls;
    s_validated_count++;
}

// Validate `cls` the first time an object of it is made
static void validate_class_once(const class_desc_t *cls) {
    if (s_validated_cap && s_validated[validated_slot(s_validated, s_validated_cap, cls)] == cls)
        return;
    char err[200];
    if (object_validate_class(cls, err, sizeof(err)) != STATUS_OK)
        fprintf(stderr, "object: class '%s' invalid: %s\n", cls->name ? cls->name : "(unnamed)", err);
    validated_add(cls);
}
#endif

struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    if (!cls)
        return NULL;
#ifndef GS_FAST
    validate_class_once(cls);
#endif
    struct object *o = (struct object *)calloc(1, sizeof(*o));
    if (!o)
        return NULL;
    o->cls = cls;
    o->instance_data = instance_data;
    o->name = name;
    o->lindex = -1;
    o->entry_index = -1;
    return o;
}

void object_set_class(struct object *o, const class_desc_t *cls) {
    if (o && cls) {
        o->cls = cls;
        s_tree_gen++;
    }
}

void object_set_owned_elsewhere(struct object *o) {
    if (o)
        o->owned_elsewhere = true;
}

bool object_owned_elsewhere(const struct object *o) {
    return o && o->owned_elsewhere;
}

void object_set_name(struct object *o, const char *name) {
    if (o && name) {
        o->name = name;
        s_tree_gen++;
    }
}

void object_delete(struct object *o) {
    if (!o)
        return;
    s_tree_gen++;
    // Fire invalidators before tearing down — listeners must drop their
    // cached node_t while the object is still inspectable, but they
    // must not dereference it after this returns.
    object_fire_invalidators(o);
    // Free the synthetic Meta node (if any) before freeing self so a
    // cached meta_node cannot outlive its inspected target. The release
    // helper short-circuits when there is nothing cached.
    meta_node_release(o);
    // Let the module release the C struct behind instance_data (and any
    // unattached collection-item wrappers it owns) before the substrate
    // frees the wrapper. Default NULL → no-op, so existing callers that
    // free their own structs are unaffected.
    if (o->dtor)
        o->dtor(o);
    if (o->parent)
        object_detach(o);
    // Children it still holds are orphaned, not freed: a node can parent
    // another device's node (a companion's bus, a cell under its I/O chip)
    // whose owner deletes it later, and must not find a freed parent then.
    while (o->first_child)
        object_detach(o->first_child);
    // Drop the weak back-link so the parent's invalidator list does not keep
    // a callback into freed memory.
    object_set_logical_parent(o, NULL, NULL, -1, NULL);
    free(o->params);
    free(o->owned_name);
    free(o);
}

void object_set_data(struct object *o, void *instance_data) {
    if (o)
        o->instance_data = instance_data;
}

void object_set_params(struct object *o, const void *params, size_t size) {
    if (!o)
        return;
    free(o->params);
    o->params = NULL;
    if (params && size) {
        o->params = malloc(size);
        if (o->params)
            memcpy(o->params, params, size);
    }
}

const void *object_params(const struct object *o) {
    return o ? o->params : NULL;
}

void object_set_owned_name(struct object *o, const char *name) {
    if (!o || !name)
        return;
    char *copy = strdup(name);
    if (!copy)
        return;
    free(o->owned_name);
    o->owned_name = copy;
    o->name = copy;
}

void object_delete_tree(struct object *o) {
    if (!o)
        return;
    // Post-order: tear down every owned (attached) child first, depth-first.
    // Each recursive call detaches the child from `o`, so the loop drains
    // first_child until none remain. Reference edges and indexed-collection
    // items are callback-backed (never attached) and so are never visited.
    while (o->first_child) {
        if (o->first_child->owned_elsewhere)
            object_detach(o->first_child); // its owner deletes it
        else
            object_delete_tree(o->first_child);
    }
    // Now `o` has no owned children; tear `o` itself down via the shared path
    // (fires invalidators, releases meta, runs the destructor, frees).
    object_delete(o);
}

void object_destroy(struct object **slot) {
    if (!slot || !*slot)
        return;
    // object_delete detaches, so no caller needs its own object_detach
    object_delete_tree(*slot);
    *slot = NULL;
}

void object_set_destructor(struct object *o, object_dtor_fn dtor) {
    if (o)
        o->dtor = dtor;
}

void object_register_invalidator(struct object *o, node_invalidate_fn cb, void *ud) {
    if (!o || !cb)
        return;
    struct invalidator *inv = (struct invalidator *)calloc(1, sizeof(*inv));
    if (!inv)
        return;
    inv->cb = cb;
    inv->ud = ud;
    // Append to keep firing order = registration order.
    struct invalidator **link = &o->invalidators;
    while (*link)
        link = &(*link)->next;
    *link = inv;
}

void object_unregister_invalidator(struct object *o, node_invalidate_fn cb, void *ud) {
    if (!o || !cb)
        return;
    struct invalidator **link = &o->invalidators;
    while (*link) {
        if ((*link)->cb == cb && (*link)->ud == ud) {
            struct invalidator *dead = *link;
            *link = dead->next;
            free(dead);
            return;
        }
        link = &(*link)->next;
    }
}

void object_fire_invalidators(struct object *o) {
    if (!o)
        return;
    struct invalidator *list = o->invalidators;
    o->invalidators = NULL; // clear first so callbacks can re-register safely
    while (list) {
        struct invalidator *next = list->next;
        if (list->cb)
            list->cb(list->ud);
        free(list);
        list = next;
    }
}

void object_attach(struct object *parent, struct object *child) {
    if (!parent || !child)
        return;
    GS_ASSERTF(child->parent == NULL, "object %s already attached", child->name ? child->name : "?");

    // NOTE: two children of one parent sharing a name is always a bug, and a
    // silent one -- storage is head-push and find_attached_child() returns the
    // first match, so a duplicate shadows the original and every path through
    // it addresses the wrong device, and nothing reports it.
    //
    // A GS_ASSERTF here would catch that class outright, and it cannot go in
    // yet: the checkpoint *restore* path constructs the new machine's objects
    // before tearing the outgoing machine's tree down, so every restore
    // transiently has two `memory`, `cpu`, `rtc`, `scsi`, ... under the same
    // parent.  It is benign (head-push means lookups resolve to the new
    // object, and the stale generation is detached immediately after -- the
    // overlap never exceeds one generation), but it makes the invariant
    // un-assertable.  Ordering restore as destroy-then-create is the
    // prerequisite; the guard belongs with that change, not ahead of it.
    child->parent = parent;
    child->next_sibling = parent->first_child;
    parent->first_child = child;
    // Stamp a monotonic sequence so ordered iteration has a stable tiebreak
    // even though storage is head-push (LIFO).
    child->attach_seq = ++s_attach_seq;
    s_tree_gen++;
}

void object_detach(struct object *child) {
    if (!child || !child->parent)
        return;
    s_tree_gen++;
    struct object *parent = child->parent;
    struct object **link = &parent->first_child;
    while (*link && *link != child)
        link = &(*link)->next_sibling;
    if (*link == child)
        *link = child->next_sibling;
    child->parent = NULL;
    child->next_sibling = NULL;
}

const class_desc_t *object_class(const struct object *o) {
    return o ? o->cls : NULL;
}
const char *object_name(const struct object *o) {
    return o ? o->name : NULL;
}
void *object_data(struct object *o) {
    return o ? o->instance_data : NULL;
}
value_t obj_u64_at(const void *block, const member_t *m) {
    if (!block)
        return val_uint(8, 0);
    size_t offset = (size_t)(uintptr_t)m->attr.user_data;
    uint64_t v;
    memcpy(&v, (const uint8_t *)block + offset, sizeof(v));
    return val_uint(8, v);
}

DEF_GETTER(obj_u64_field_get) {
    return obj_u64_at(object_data(self), m);
}

value_t obj_u32_at(const void *block, const member_t *m) {
    if (!block)
        return val_uint(4, 0);
    size_t offset = (size_t)(uintptr_t)m->attr.user_data;
    uint32_t v;
    memcpy(&v, (const uint8_t *)block + offset, sizeof(v));
    return val_uint(4, v);
}

DEF_GETTER(obj_u32_field_get) {
    return obj_u32_at(object_data(self), m);
}

// A 16-bit field of the object's block (OBJ_U16_GET)
DEF_GETTER(obj_u16_field_get) {
    const void *block = object_data(self);
    uint16_t v = 0;
    if (block)
        memcpy(&v, (const uint8_t *)block + (size_t)(uintptr_t)m->attr.user_data, sizeof(v));
    return val_uint(2, v);
}

// An 8-bit field of the object's block (OBJ_U8_GET)
DEF_GETTER(obj_u8_field_get) {
    const void *block = object_data(self);
    uint8_t v = 0;
    if (block)
        memcpy(&v, (const uint8_t *)block + (size_t)(uintptr_t)m->attr.user_data, sizeof(v));
    return val_uint(1, v);
}

// A bool (or one-byte flag) field of the object's block (OBJ_BOOL_GET):
// true when it is not zero
DEF_GETTER(obj_bool_field_get) {
    const void *block = object_data(self);
    uint8_t v = 0;
    if (block)
        memcpy(&v, (const uint8_t *)block + (size_t)(uintptr_t)m->attr.user_data, sizeof(v));
    return val_bool(v != 0);
}

// An int field of the object's block (OBJ_INT_GET)
DEF_GETTER(obj_int_field_get) {
    const void *block = object_data(self);
    int32_t v = 0;
    if (block)
        memcpy(&v, (const uint8_t *)block + (size_t)(uintptr_t)m->attr.user_data, sizeof(v));
    return val_int(v);
}

// The field an obj_field_t describes, as C converts it to a 64-bit value:
// sign-extended when the field is signed.  0 when there is no block.
static uint64_t obj_field_read(const void *block, const obj_field_t *f) {
    if (!block)
        return 0;
    const uint8_t *p = (const uint8_t *)block + f->offset;
    switch (f->size) {
    case 1: {
        uint8_t v;
        memcpy(&v, p, 1);
        return f->is_signed ? (uint64_t)(int64_t)(int8_t)v : v;
    }
    case 2: {
        uint16_t v;
        memcpy(&v, p, 2);
        return f->is_signed ? (uint64_t)(int64_t)(int16_t)v : v;
    }
    case 4: {
        uint32_t v;
        memcpy(&v, p, 4);
        return f->is_signed ? (uint64_t)(int64_t)(int32_t)v : v;
    }
    default: {
        uint64_t v;
        memcpy(&v, p, 8);
        return v;
    }
    }
}

// A field at a value width of its own (OBJ_UINT_GET_W)
DEF_GETTER(obj_field_uint_get) {
    const obj_field_t *f = m->attr.user_data;
    return val_uint(f->width, obj_field_read(object_data(self), f));
}

// A field as a flag (OBJ_FLAG_GET)
DEF_GETTER(obj_field_flag_get) {
    return val_bool(obj_field_read(object_data(self), m->attr.user_data) != 0);
}

struct object *object_parent(struct object *o) {
    return o ? o->parent : NULL;
}

// Invalidator registered on a logical parent: the parent is going away, so
// the child forgets it (it stays alive; it just loses its path).
static void logical_parent_gone(void *ud) {
    struct object *child = (struct object *)ud;
    child->lparent = NULL;
    free(child->lname);
    child->lname = NULL;
    child->lindex = -1;
    child->lkeyed = false;
}

void object_set_logical_parent(struct object *obj, struct object *parent, const char *name, int index,
                               const char *key) {
    s_tree_gen++;
    if (!obj)
        return;
    // Replace any previous link, including its registration on the old parent.
    if (obj->lparent)
        object_unregister_invalidator(obj->lparent, logical_parent_gone, obj);
    free(obj->lname);
    obj->lparent = NULL;
    obj->lname = NULL;
    obj->lindex = -1;
    obj->lkeyed = false;
    if (!parent || parent == obj)
        return;
    if (key) {
        GS_ASSERTF(object_valid_key(key), "logical parent key '%s' is not a short identifier", key);
        obj->lname = strdup(key);
        obj->lkeyed = true;
    } else if (name) {
        obj->lname = strdup(name);
    } else if (index < 0) {
        return; // nothing to name the segment with
    }
    if ((key || name) && !obj->lname)
        return; // out of memory: no link rather than a half one
    obj->lindex = (key || name) ? -1 : index;
    obj->lparent = parent;
    object_register_invalidator(parent, logical_parent_gone, obj);
}

struct object *object_logical_parent(struct object *o) {
    return o ? o->lparent : NULL;
}

const char *object_logical_name(struct object *o) {
    return (o && o->lparent && !o->lkeyed) ? o->lname : NULL;
}

int object_logical_index(struct object *o) {
    return (o && o->lparent && !o->lname) ? o->lindex : -1;
}

const char *object_logical_key(struct object *o) {
    return (o && o->lparent && o->lkeyed) ? o->lname : NULL;
}

bool object_valid_key(const char *key) {
    if (!key || !*key)
        return false;
    size_t n = 0;
    for (const char *p = key; *p; p++, n++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '.' || c == '-'))
            return false;
    }
    return n <= OBJ_KEY_MAX;
}

void object_each_attached(struct object *o, void (*fn)(struct object *parent, struct object *child, void *ud),
                          void *ud) {
    if (!o || !fn)
        return;
    for (struct object *c = o->first_child; c; c = c->next_sibling)
        fn(o, c, ud);
}

void object_set_label(struct object *o, const char *label) {
    if (o)
        o->label = label;
}

const char *object_label(struct object *o) {
    if (!o)
        return NULL;
    return o->label ? o->label : o->name;
}

void object_set_order(struct object *o, int order) {
    if (o)
        o->order = order;
}

struct object *object_claim(struct object *node, const class_desc_t *cls, void *instance_data, const char *name,
                            struct object *parent) {
    // A node of another class is some other object's (a family's construct
    // whose shared code makes a node of its own class): this device gets a
    // new one.  A node of this class is taken once, before it has data.
    if (node && node->cls == cls) {
        GS_ASSERTF(!node->instance_data && !node->claimed, "object_claim: '%s' was claimed already",
                   node->name ? node->name : "?");
        if (!node->instance_data && !node->claimed) {
            node->instance_data = instance_data;
            node->claimed = true;
            return node;
        }
    }
    struct object *o = object_new(cls, instance_data, name);
    if (o && parent)
        object_attach(parent, o);
    return o;
}

bool object_claimed(const struct object *o) {
    return o && o->claimed;
}

struct object *object_attach_new(struct object *parent, const class_desc_t *cls, void *instance_data, const char *name,
                                 const char *label, int order) {
    struct object *o = object_new(cls, instance_data, name);
    if (o && parent)
        object_attach(parent, o);
    if (!o)
        return NULL;
    if (label)
        object_set_label(o, label);
    object_set_order(o, order);
    return o;
}

int object_order(struct object *o) {
    return o ? o->order : 0;
}

void object_set_category(struct object *o, uint16_t category) {
    if (o)
        o->category = (uint16_t)(category & M_CAT_MASK);
}

uint16_t object_category(struct object *o) {
    return o ? o->category : (uint16_t)M_CAT_BASIC;
}

void object_set_doc(struct object *o, const char *doc) {
    if (o)
        o->doc = doc;
}

const char *object_doc(struct object *o) {
    if (!o)
        return "";
    if (o->doc)
        return o->doc;
    if (o->cls && o->cls->doc)
        return o->cls->doc;
    return "";
}

void object_set_domain(struct object *o, uint8_t domain) {
    if (o)
        o->domain = domain;
}

uint8_t object_domain(struct object *o) {
    return o ? o->domain : (uint8_t)OBJ_DOMAIN_EMULATOR;
}

const char *object_domain_name(uint8_t domain) {
    switch (domain) {
    case OBJ_DOMAIN_MACHINE:
        return "machine";
    case OBJ_DOMAIN_NETWORK:
        return "network";
    default:
        return "emulator";
    }
}

// Visit attached children in ascending (order, attach_seq). Fan-out is
// small (≤ tens), so a gather-then-insertion-sort into a fixed scratch
// array is fine; we fall back to raw order if the count exceeds the
// scratch capacity (no heap allocation on this path).
void object_each_attached_ordered(struct object *o, void (*fn)(struct object *parent, struct object *child, void *ud),
                                  void *ud) {
    if (!o || !fn)
        return;
    enum { MAX_SORTED = 128 };
    struct object *buf[MAX_SORTED];
    size_t n = 0;
    bool overflow = false;
    for (struct object *c = o->first_child; c; c = c->next_sibling) {
        if (n >= MAX_SORTED) {
            overflow = true;
            break;
        }
        buf[n++] = c;
    }
    if (overflow) {
        // Degenerate fan-out: keep it correct (visit all) even if unsorted.
        for (struct object *c = o->first_child; c; c = c->next_sibling)
            fn(o, c, ud);
        return;
    }
    // Stable insertion sort by (order, attach_seq).
    for (size_t i = 1; i < n; i++) {
        struct object *key = buf[i];
        size_t j = i;
        while (j > 0 && (buf[j - 1]->order > key->order ||
                         (buf[j - 1]->order == key->order && buf[j - 1]->attach_seq > key->attach_seq))) {
            buf[j] = buf[j - 1];
            j--;
        }
        buf[j] = key;
    }
    for (size_t i = 0; i < n; i++)
        fn(o, buf[i], ud);
}

// The growing name list object_member_names builds
typedef struct {
    value_t *items;
    size_t len;
    size_t cap;
    bool oom; // a push failed; the list must not be returned short
} member_names_acc_t;

// Append `name` (NULL is skipped), noting a failed push
static void member_names_push(member_names_acc_t *acc, const char *name) {
    if (name && !val_list_push(&acc->items, &acc->len, &acc->cap, val_str(name)))
        acc->oom = true;
}

// object_each_attached_ordered visitor: collect the child's name
static void member_names_collect(struct object *parent, struct object *child, void *ud) {
    (void)parent;
    member_names_push((member_names_acc_t *)ud, object_name(child));
}

value_t object_member_names(struct object *o, member_kind_t kind) {
    member_names_acc_t acc = {0};
    const class_desc_t *cls = o ? object_class(o) : NULL;
    for (size_t i = 0; cls && i < cls->n_members; i++)
        if (cls->members[i].kind == kind)
            member_names_push(&acc, cls->members[i].name);
    // Children also include the runtime-attached ones, in display order
    if (o && kind == MK_CHILD)
        object_each_attached_ordered(o, member_names_collect, &acc);
    if (acc.oom) {
        // A truncated schema reads as the complete one: error instead
        for (size_t i = 0; i < acc.len; i++)
            value_free(&acc.items[i]);
        free(acc.items);
        return val_err("out of memory");
    }
    return val_list(acc.items, acc.len);
}

const member_t *class_find_member(const class_desc_t *cls, const char *name) {
    if (!cls || !name || !cls->members)
        return NULL;
    for (size_t i = 0; i < cls->n_members; i++) {
        const member_t *m = &cls->members[i];
        if (m->name && strcmp(m->name, name) == 0)
            return m;
    }
    return NULL;
}

bool arg_has_default(const arg_decl_t *a) {
    const value_t *d = a ? a->default_value : NULL;
    if (!d || d->kind == VK_NONE)
        return false;
    return !(d->kind == VK_STRING && (!d->s || !*d->s)); // "" means none given
}

void arg_doc_text(const arg_decl_t *a, char *buf, size_t size) {
    if (!buf || !size)
        return;
    const char *doc = (a && a->doc) ? a->doc : "";
    if (a && a->default_doc)
        snprintf(buf, size, "%s%somitted: %s", doc, *doc ? "; " : "", a->default_doc);
    else
        snprintf(buf, size, "%s", doc);
}

// Look up a statically-attached child by name (one of the parent's
// linked children). Used when the class declares a named child without
// providing its own lookup callback.
static struct object *find_attached_child(struct object *parent, const char *name) {
    if (!parent || !name)
        return NULL;
    for (struct object *c = parent->first_child; c; c = c->next_sibling)
        if (c->name && strcmp(c->name, name) == 0)
            return c;
    return NULL;
}

// === Reserved words / name validation =======================================
//
// One closed list. Match string equality (case-sensitive) — identifiers
// are case-sensitive everywhere else in the codebase. This is the set
// docs/internals/core/object/object-model.md ("Reserved words") documents.

// Pure identifier: [A-Za-z_][A-Za-z0-9_]*
static bool is_valid_identifier(const char *name) {
    if (!name || !*name)
        return false;
    if (!(isalpha((unsigned char)name[0]) || name[0] == '_'))
        return false;
    for (const char *p = name + 1; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_'))
            return false;
    }
    return true;
}

status_t object_validate_name(const char *name, char *err_buf, size_t err_size) {
    if (!is_valid_identifier(name)) {
        if (err_buf && err_size)
            snprintf(err_buf, err_size, "not a valid identifier: '%s'", name ? name : "(null)");
        return STATUS_E_INVAL;
    }
    // Every reader of a name copies it into OBJ_IDENT_MAX + 1 bytes and
    // refuses a longer one, so a longer name could be bound but never read
    if (strlen(name) > OBJ_IDENT_MAX) {
        if (err_buf && err_size)
            snprintf(err_buf, err_size, "identifier too long: '%.16s...' (max %d)", name, OBJ_IDENT_MAX);
        return STATUS_E_INVAL;
    }
    if (object_is_reserved_word(name)) {
        if (err_buf && err_size)
            snprintf(err_buf, err_size, "'%s' is a reserved word", name);
        return STATUS_E_INVAL;
    }
    return STATUS_OK;
}

// A VK_ENUM table must be NULL-terminated: validate_slot and the tab completer
// both walk one looking for the sentinel, so a table without it reads past its
// own end.  Checking only [0] would catch an absent table and miss an
// unterminated one.
//
// The bound is generous: it exists so a malformed table is a validation
// failure rather than a walk off the end, not to limit real enums.
#define OBJ_MAX_ENUM_VALUES 256

// Entries in a NULL-terminated enum table: the one scan validate_slot and the
// result check share. The descriptors carry no count, so it runs per call.
static size_t enum_table_len(const char *const *table) {
    size_t n = 0;
    while (table && table[n])
        n++;
    return n;
}

static bool enum_table_ok(const char *const *table) {
    if (!table || !table[0])
        return false;
    for (size_t i = 0; i < OBJ_MAX_ENUM_VALUES; i++)
        if (!table[i])
            return true;
    return false;
}

// Helper for the method-arg width checks.
static bool width_is_supported(uint8_t w) {
    // 0 = unconstrained, 1/2/4/8 = integer widths, 10 = FPU extended.
    return w == 0 || w == 1 || w == 2 || w == 4 || w == 8 || w == 10;
}
status_t object_validate_class(const class_desc_t *cls, char *err_buf, size_t err_size) {
    if (!cls) {
        if (err_buf && err_size)
            snprintf(err_buf, err_size, "class is NULL");
        return STATUS_E_INVAL;
    }
    if (!cls->name || !is_valid_identifier(cls->name)) {
        if (err_buf && err_size)
            snprintf(err_buf, err_size, "invalid class name");
        return STATUS_E_INVAL;
    }
    for (size_t i = 0; i < cls->n_members; i++) {
        const member_t *m = &cls->members[i];
        char sub_err[160];
        if (object_validate_name(m->name, sub_err, sizeof(sub_err)) != STATUS_OK) {
            if (err_buf && err_size)
                snprintf(err_buf, err_size, "class %s member[%zu]: %s", cls->name, i, sub_err);
            return STATUS_E_INVAL;
        }
        // `meta` is reserved for the synthetic introspection node.
        if (m->name && strcmp(m->name, "meta") == 0) {
            if (err_buf && err_size)
                snprintf(err_buf, err_size, "class %s: 'meta' is reserved for introspection", cls->name);
            return STATUS_E_INVAL;
        }
        // Duplicate-name check within the class.
        for (size_t j = 0; j < i; j++) {
            if (cls->members[j].name && strcmp(cls->members[j].name, m->name) == 0) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "class %s: duplicate member '%s'", cls->name, m->name);
                return STATUS_E_INVAL;
            }
        }

        // member_t.flags holds the visibility category and nothing else.
        if (m->flags & ~M_CAT_MASK) {
            if (err_buf && err_size)
                snprintf(err_buf, err_size, "%s.%s: flags 0x%x outside the category bits", cls->name, m->name,
                         (unsigned)m->flags);
            return STATUS_E_INVAL;
        }

        // Every attribute and method carries doc text.  The object tree is the
        // documentation -- `help machine.via1` is what a reader has instead of
        // a manual -- so a member without a `.doc` is a member that silently
        // documents nothing, and 76 of them had accumulated before anything
        // checked.  Debug builds only: the shipping build trusts the strings
        // the debug build proved are there, and does not carry the check.
        if ((m->kind == MK_ATTR || m->kind == MK_METHOD) && (!m->doc || !m->doc[0])) {
            if (err_buf && err_size)
                snprintf(err_buf, err_size, "%s.%s: %s has no .doc text", cls->name, m->name,
                         m->kind == MK_ATTR ? "attribute" : "method");
            return STATUS_E_INVAL;
        }

        // A method with no args[] table opts out of validation entirely, so
        // it must not also claim an arity: a variadic method declares an
        // OBJ_ARG_REST slot instead.
        if (m->kind == MK_METHOD && !m->method.args && m->method.nargs != 0) {
            if (err_buf && err_size)
                snprintf(err_buf, err_size, "%s.%s: nargs %d without an args[] table", cls->name, m->name,
                         m->method.nargs);
            return STATUS_E_INVAL;
        }

        // Method-arg ordering / coercion invariants.
        if (m->kind == MK_METHOD && m->method.args && m->method.nargs > 0) {
            const arg_decl_t *args = m->method.args;
            int nargs = m->method.nargs;
            bool seen_optional = false;
            int rest_count = 0;
            for (int a = 0; a < nargs; a++) {
                const arg_decl_t *p = &args[a];
                bool is_opt = (p->validation_flags & OBJ_ARG_OPTIONAL) != 0;
                bool is_rest = (p->validation_flags & OBJ_ARG_REST) != 0;
                if (is_rest) {
                    rest_count++;
                    if (a != nargs - 1) {
                        if (err_buf && err_size)
                            snprintf(err_buf, err_size, "%s.%s: rest arg '%s' must be the last parameter", cls->name,
                                     m->name, p->name ? p->name : "?");
                        return STATUS_E_INVAL;
                    }
                    if (is_opt) {
                        if (err_buf && err_size)
                            snprintf(err_buf, err_size, "%s.%s: rest arg '%s' must not also be optional", cls->name,
                                     m->name, p->name ? p->name : "?");
                        return STATUS_E_INVAL;
                    }
                }
                if (is_opt)
                    seen_optional = true;
                if (!is_opt && !is_rest && seen_optional) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: required arg '%s' follows optional", cls->name, m->name,
                                 p->name ? p->name : "?");
                    return STATUS_E_INVAL;
                }
                // "Any kind" is VK_ANY; VK_NONE on an argument slot reads as
                // "takes nothing" to every client (meta.members, help)
                if (p->kind == VK_NONE) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: arg '%s' is VK_NONE (use VK_ANY for any kind)", cls->name,
                                 m->name, p->name ? p->name : "?");
                    return STATUS_E_INVAL;
                }
                if (p->default_value && !is_opt) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: arg '%s' has default but is not optional", cls->name,
                                 m->name, p->name ? p->name : "?");
                    return STATUS_E_INVAL;
                }
                if (p->default_value && p->default_value->kind != p->kind) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: default for arg '%s' is %s, declared %s", cls->name,
                                 m->name, p->name ? p->name : "?", value_kind_name(p->default_value->kind),
                                 value_kind_name(p->kind));
                    return STATUS_E_INVAL;
                }
                if (p->default_value && p->default_doc) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: arg '%s' has both a default and a default_doc", cls->name,
                                 m->name, p->name ? p->name : "?");
                    return STATUS_E_INVAL;
                }
                if (p->kind == VK_ENUM && !enum_table_ok(p->enum_values)) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size,
                                 "%s.%s: arg '%s' is VK_ENUM but has a missing or unterminated enum_values table",
                                 cls->name, m->name, p->name ? p->name : "?");
                    return STATUS_E_INVAL;
                }
                if (!width_is_supported(p->width)) {
                    if (err_buf && err_size)
                        snprintf(err_buf, err_size, "%s.%s: arg '%s' has unsupported width %u (allowed: 0,1,2,4,8,10)",
                                 cls->name, m->name, p->name ? p->name : "?", p->width);
                    return STATUS_E_INVAL;
                }
            }
            if (rest_count > 1) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "%s.%s: only one rest arg allowed", cls->name, m->name);
                return STATUS_E_INVAL;
            }
        }

        // Collection invariants: one per class, and a way to reach its entries.
        if (member_is_collection(m)) {
            const collection_desc_t *c = m->child.collection;
            const char *why = NULL;
            if (class_collection(cls) != m)
                why = "a class has at most one collection member";
            else if (!c->by_index.get && !c->by_key.lookup)
                why = "a collection needs by_index.get or by_key.lookup";
            else if (c->by_index.next && !c->by_index.get)
                why = "by_index.next needs by_index.get";
            else if (c->by_key.next_key && !c->by_key.lookup)
                why = "by_key.next_key needs by_key.lookup";
            if (why) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "%s.%s: %s", cls->name, m->name, why);
                return STATUS_E_INVAL;
            }
        }

        // Attribute-slot invariants.
        if (m->kind == MK_ATTR) {
            if (m->attr.validation_flags & (OBJ_ARG_OPTIONAL | OBJ_ARG_REST)) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "%s.%s: arg-only flag set on attribute slot", cls->name, m->name);
                return STATUS_E_INVAL;
            }
            // VK_ANY is a method-slot sentinel: an attribute needs a
            // concrete kind so the getter/setter round-trip and the
            // formatters have something to agree on.
            if (m->attr.type == VK_ANY) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "%s.%s: VK_ANY is not a valid attribute kind", cls->name, m->name);
                return STATUS_E_INVAL;
            }
            // A writable VK_ENUM slot needs the table: node_set's VK_STRING ->
            // VK_ENUM coercion is the only thing that reads `enum_values` on an
            // attribute, and without a table it can only reject the write.
            // A read-only slot does not -- its getter builds the value with
            // val_enum(), carrying the table inside the value, which is how
            // image.type, scsi_bus.phase, scsi_device.type and floppy.type all
            // work.  Demanding a second copy in the descriptor would be asking
            // for two tables that can disagree.
            if (m->attr.type == VK_ENUM && m->attr.set && !enum_table_ok(m->attr.enum_values)) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size,
                             "%s.%s: writable VK_ENUM attribute has a missing or unterminated enum_values table",
                             cls->name, m->name);
                return STATUS_E_INVAL;
            }
            if (!width_is_supported(m->attr.width)) {
                if (err_buf && err_size)
                    snprintf(err_buf, err_size, "%s.%s: attribute has unsupported width %u (allowed: 0,1,2,4,8,10)",
                             cls->name, m->name, m->attr.width);
                return STATUS_E_INVAL;
            }
        }
    }
    return STATUS_OK;
}

void object_member_doc_gaps(const member_t *m, object_doc_gap_fn report, void *ud) {
    if (!m || !report || m->kind != MK_METHOD)
        return;
    bool basic = member_is_basic(m);
    for (int k = 0; k < m->method.nargs && m->method.args; k++) {
        const arg_decl_t *a = &m->method.args[k];
        if (basic && (!a->doc || !*a->doc))
            report(m, a, "argument has no doc", ud);
        if (a->kind == VK_ANY && !(a->validation_flags & OBJ_ARG_POLY))
            report(m, a, "untyped argument (VK_ANY) without OBJ_ARG_POLY", ud);
    }
    if (m->method.result == VK_ANY && !m->method.result_doc)
        report(m, NULL, "VK_ANY result without result_doc", ud);
}

// === Tree walk ===============================================================

// An open-addressed set of pointers, for the walk's visited objects and
// classes.
typedef struct {
    const void **slots;
    size_t cap, n;
} ptr_set_t;

// Hash a pointer onto a power-of-two table.
static size_t ptr_hash(const void *p, size_t cap) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= (uintptr_t)0x9E3779B97F4A7C15ull;
    return (size_t)(x >> 7) & (cap - 1);
}

// Add `p`; false when it was already there (or the set cannot grow).
static bool ptr_set_add(ptr_set_t *s, const void *p) {
    if ((s->n + 1) * 2 > s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 256;
        const void **t = (const void **)calloc(cap, sizeof(*t));
        if (!t)
            return false;
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->slots[i])
                continue;
            size_t h = ptr_hash(s->slots[i], cap);
            while (t[h])
                h = (h + 1) & (cap - 1);
            t[h] = s->slots[i];
        }
        free(s->slots);
        s->slots = t;
        s->cap = cap;
    }
    size_t h = ptr_hash(p, s->cap);
    while (s->slots[h]) {
        if (s->slots[h] == p)
            return false;
        h = (h + 1) & (s->cap - 1);
    }
    s->slots[h] = p;
    s->n++;
    return true;
}

typedef struct {
    const object_visitor_t *v;
    void *ud;
    ptr_set_t objects, classes;
} walk_t;

static void walk_object(walk_t *w, struct object *o, const member_t *via, const char *fallback, bool basic);

// "<path>.<name>", or the name at the root; false when it does not fit.
static bool join_path(char *out, size_t size, const char *path, const char *name) {
    return snprintf(out, size, "%s%s%s", path, *path ? "." : "", name) < (int)size;
}

typedef struct {
    walk_t *w;
    const char *path;
    bool basic;
} walk_attached_t;

static void walk_attached(struct object *parent, struct object *child, void *ud) {
    (void)parent;
    walk_attached_t *a = (walk_attached_t *)ud;
    if (!object_name(child))
        return;
    char p[OBJ_PATH_MAX];
    if (!join_path(p, sizeof(p), a->path, object_name(child)))
        return;
    walk_object(a->w, child, NULL, p, a->basic && (object_category(child) & M_CAT_MASK) == M_CAT_BASIC);
}

// Visit `o` once, under its canonical path (else `fallback`, the path it was
// reached by), then its members, named children, entries and attached
// children.
static void walk_object(walk_t *w, struct object *o, const member_t *via, const char *fallback, bool basic) {
    if (!o || !ptr_set_add(&w->objects, o))
        return;
    const class_desc_t *cls = object_class(o);
    bool first = cls && ptr_set_add(&w->classes, cls);
    char path[OBJ_PATH_MAX];
    object_compute_path(o, path, sizeof(path));
    if (!path[0] && o != object_root() && snprintf(path, sizeof(path), "%s", fallback) >= (int)sizeof(path))
        return;
    if (w->v->object && !w->v->object(o, via, path, basic, first, w->ud))
        return;
    // Below an entry or a named child nothing counts as the basic tier.
    bool sub_basic = via ? false : basic;
    for (size_t i = 0; cls && i < cls->n_members; i++) {
        const member_t *m = &cls->members[i];
        if (!m->name)
            continue;
        char mpath[OBJ_PATH_MAX];
        if (!join_path(mpath, sizeof(mpath), path, m->name))
            continue;
        if (w->v->member)
            w->v->member(o, m, mpath, first, w->ud);
        if (m->kind != MK_CHILD)
            continue;
        if (!m->child.collection) {
            if (m->child.lookup)
                walk_object(w, object_named_child(o, m), m, mpath, sub_basic && (m->flags & M_CAT_MASK) == M_CAT_BASIC);
            continue;
        }
        char ep[OBJ_PATH_MAX];
        for (int k = object_child_next(o, m, -1); k >= 0; k = object_child_next(o, m, k)) {
            if (snprintf(ep, sizeof(ep), "%s[%d]", path, k) < (int)sizeof(ep))
                walk_object(w, object_entry_at(o, m, k), m, ep, false);
        }
        for (const char *k = object_child_next_key(o, m, NULL); k; k = object_child_next_key(o, m, k)) {
            if (snprintf(ep, sizeof(ep), "%s[\"%s\"]", path, k) < (int)sizeof(ep))
                walk_object(w, object_entry_by_key(o, m, k), m, ep, false);
        }
    }
    walk_attached_t a = {.w = w, .path = path, .basic = sub_basic};
    object_each_attached_ordered(o, walk_attached, &a);
}

void object_walk(struct object *start, const object_visitor_t *v, void *ud) {
    if (!start || !v)
        return;
    walk_t w = {.v = v, .ud = ud};
    walk_object(&w, start, NULL, "", true);
    free(w.objects.slots);
    free(w.classes.slots);
}

// === Path resolution =========================================================
//
// A path is a sequence of segments separated by '.'. A segment is one of:
//   identifier     resolves a named member or named child
//   integer        sugar for an indexed child of the current node
//   [integer]      explicit index form (index brackets close back into the
//                   same path; the closing ']' is consumed)
//
// Method-call surface forms (`step(1000)` / `step 1000`) are not
// recognised here — methods resolve as nodes; the caller invokes them
// via node_call.

// Skip leading whitespace.
static const char *skip_ws(const char *p) {
    while (p && *p && isspace((unsigned char)*p))
        p++;
    return p;
}

// Read an integer at *p through the one integer grammar the object model
// has, parse_integer_literal (parse.c).  On success writes the value into
// *out and returns the position after the digits; NULL if none was found.
//
// This was a third hand-rolled scanner accepting decimal, 0x and 0b -- while
// parse_integer_literal also accepts 0o, 0d, `$`, `_` separators and u/i
// suffixes, and node_child's accepted base-0 octal.  Three grammars, all
// reachable from path resolution.
static const char *parse_int(const char *p, long long *out) {
    if (!p)
        return NULL;
    const char *q = p;
    value_t v = parse_integer_literal(&q);
    if (val_is_error(&v)) {
        value_free(&v);
        return NULL;
    }
    bool ok = false;
    int64_t iv = val_as_i64(&v, &ok);
    value_free(&v);
    if (!ok)
        return NULL;
    *out = (long long)iv;
    return q;
}

// Try to read an identifier. On success copies up to buf_size-1 chars
// into buf and returns the position after the identifier. Returns NULL
// if no identifier was recognised at *p.
static const char *parse_ident(const char *p, char *buf, size_t buf_size) {
    if (!p || !buf || buf_size == 0)
        return NULL;
    if (!(isalpha((unsigned char)*p) || *p == '_'))
        return NULL;
    size_t i = 0;
    while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
        if (i + 1 < buf_size)
            buf[i++] = *p;
        p++;
    }
    buf[i] = '\0';
    return p;
}

const member_t *class_collection(const class_desc_t *cls) {
    for (size_t i = 0; cls && i < cls->n_members; i++)
        if (member_is_collection(&cls->members[i]))
            return &cls->members[i];
    return NULL;
}

int object_child_next(struct object *self, const member_t *m, int prev) {
    if (!member_is_collection(m))
        return OBJECT_CHILD_NONE;
    const collection_desc_t *c = m->child.collection;
    if (c->by_index.next)
        return c->by_index.next(self, prev);
    if (!c->by_index.get)
        return OBJECT_CHILD_NONE;
    for (int i = prev < 0 ? 0 : prev + 1; i < c->by_index.slots; i++)
        if (c->by_index.get(self, i))
            return i;
    return OBJECT_CHILD_NONE;
}

const char *object_child_next_key(struct object *self, const member_t *m, const char *prev) {
    if (!member_is_collection(m) || !m->child.collection->by_key.next_key)
        return NULL;
    return m->child.collection->by_key.next_key(self, prev);
}

uint32_t object_collection_count(struct object *self, const member_t *m) {
    if (!member_is_collection(m))
        return 0;
    uint32_t n = 0;
    if (m->child.collection->by_index.get) {
        for (int i = object_child_next(self, m, -1); i >= 0; i = object_child_next(self, m, i))
            n++;
    } else {
        for (const char *k = object_child_next_key(self, m, NULL); k; k = object_child_next_key(self, m, k))
            n++;
    }
    return n;
}

// `count` for a collection container with no count of its own: its live
// entries.
static DEF_GETTER(synth_count_get) {
    return val_uint(4, object_collection_count(self, class_collection(object_class(self))));
}

static const member_t k_synth_count = {
    .kind = MK_ATTR,
    .name = "count",
    .doc = "Live entries in the collection",
    .attr = {.type = VK_UINT, .width = 4, .get = synth_count_get}
};

// --- Construction parameters as attributes (object.h) ------------------------

static object_params_provider_fn s_params_provider;

void object_set_params_provider(object_params_provider_fn fn) {
    s_params_provider = fn;
}

const value_t *object_described_params(struct object *o) {
    const value_t *p = (o && s_params_provider) ? s_params_provider(o) : NULL;
    return p && p->kind == VK_MAP ? p : NULL;
}

static DEF_GETTER(param_attr_get) {
    const value_t *v = value_map_get(object_described_params(self), m->name);
    return v ? value_dup(v) : val_err("%s: no such parameter", m->name);
}

// One synthetic attribute member per (parameter name, kind): what a path
// segment naming a parameter resolves to.  Interned for the process.
static const member_t *param_member(const char *name, value_kind_t kind) {
    static member_t **s_members;
    static size_t s_n, s_cap;
    for (size_t i = 0; i < s_n; i++)
        if (s_members[i]->attr.type == kind && strcmp(s_members[i]->name, name) == 0)
            return s_members[i];
    if (s_n == s_cap) {
        member_t **p = gs_grow(s_members, &s_cap, s_n + 1, sizeof *p, 32);
        if (!p)
            return NULL;
        s_members = p;
    }
    member_t *m = calloc(1, sizeof *m);
    char *n = strdup(name);
    if (!m || !n) {
        free(m);
        free(n);
        return NULL;
    }
    m->kind = MK_ATTR;
    m->name = n;
    m->doc = "A construction parameter (the object's entry in the machine's description)";
    m->attr.type = kind;
    m->attr.get = param_attr_get;
    s_members[s_n++] = m;
    return m;
}

// Safety net for object_set_logical_parent: a callback-backed child whose
// creator did not register its logical parent gets one the first time the
// resolver hands it out, so it still has a path.  Owning (attached) children
// are left alone.
static void adopt_logical(struct object *child, const member_t *m, struct object *parent, const char *name, int index,
                          const char *key) {
    (void)m;
    if (!child || child->parent || child->lparent)
        return;
    if (key && !object_valid_key(key))
        return;
    object_set_logical_parent(child, parent, name, index, key);
}

struct object *object_entry_at(struct object *self, const member_t *m, int index) {
    if (!member_is_collection(m) || index < 0 || !m->child.collection->by_index.get)
        return NULL;
    struct object *o = m->child.collection->by_index.get(self, index);
    adopt_logical(o, m, self, NULL, index, NULL);
    return o;
}

struct object *object_entry_by_key(struct object *self, const member_t *m, const char *key) {
    if (!member_is_collection(m) || !key || !m->child.collection->by_key.lookup)
        return NULL;
    struct object *o = m->child.collection->by_key.lookup(self, key);
    adopt_logical(o, m, self, NULL, -1, key);
    return o;
}

struct object *object_named_child(struct object *self, const member_t *m) {
    if (!m || m->kind != MK_CHILD || m->child.collection)
        return NULL;
    struct object *o = m->child.lookup ? m->child.lookup(self, m->name) : NULL;
    if (o)
        adopt_logical(o, m, self, m->name, -1, NULL);
    else
        o = find_attached_child(self, m->name);
    return o;
}

// === Collection containers ===================================================

// A container class built for a collection descriptor by
// object_collection_new: the entries member, then the descriptor's verbs.
// Built once per descriptor and kept for the process, like a static one.
typedef struct generated_class {
    const collection_desc_t *coll;
    class_desc_t cls;
    struct generated_class *next;
    member_t members[];
} generated_class_t;

static generated_class_t *s_generated;

static const class_desc_t *collection_class(const collection_desc_t *coll) {
    for (generated_class_t *g = s_generated; g; g = g->next)
        if (g->coll == coll)
            return &g->cls;
    size_t n = 1 + coll->n_verbs;
    generated_class_t *g = (generated_class_t *)calloc(1, sizeof(*g) + n * sizeof(member_t));
    if (!g)
        return NULL;
    g->members[0] = (member_t)OBJ_ENTRIES(coll, coll->entries_doc);
    if (coll->n_verbs)
        memcpy(&g->members[1], coll->verbs, coll->n_verbs * sizeof(member_t));
    g->cls = (class_desc_t){.name = coll->name, .members = g->members, .n_members = n, .doc = coll->doc};
    g->coll = coll;
    g->next = s_generated;
    s_generated = g;
    return &g->cls;
}

struct object *object_collection_new(const collection_desc_t *coll, void *data, const char *name) {
    const class_desc_t *cls = coll ? collection_class(coll) : NULL;
    return cls ? object_new(cls, data, name) : NULL;
}

// === Entry caches ============================================================

// One entry of an object_cache: made at `index`, or under `key`.
struct object_cache_slot {
    int index; // -1 for a keyed entry
    char *key; // owned; NULL for an indexed entry
    struct object *obj;
};

// The cache's container is being freed: its entries lose their path, not
// their life.
static void cache_parent_gone(void *ud) {
    ((object_cache_t *)ud)->parent = NULL;
}

// Point one entry's logical parent at the cache's container.
static void cache_link(const object_cache_t *c, const struct object_cache_slot *e) {
    if (e->key && !object_valid_key(e->key))
        return;
    object_set_logical_parent(e->obj, c->parent, NULL, e->key ? -1 : e->index, e->key);
}

// Make a new entry and record it.
static struct object *cache_add(object_cache_t *c, int index, const char *key, void *data) {
    if (c->n == c->cap) {
        struct object_cache_slot *t = (struct object_cache_slot *)gs_grow(c->slots, &c->cap, (size_t)c->n + 1,
                                                                          sizeof(struct object_cache_slot), 8);
        if (!t)
            return NULL;
        c->slots = t;
    }
    char *k = key ? strdup(key) : NULL;
    if (key && !k)
        return NULL;
    struct object *o = object_new(c->cls, data, c->name);
    if (!o) {
        free(k);
        return NULL;
    }
    o->entry_index = index;
    struct object_cache_slot *e = &c->slots[c->n++];
    *e = (struct object_cache_slot){.index = index, .key = k, .obj = o};
    if (c->parent)
        cache_link(c, e);
    return o;
}

struct object *object_cache_find(const object_cache_t *c, int index) {
    for (int i = 0; c && i < c->n; i++)
        if (!c->slots[i].key && c->slots[i].index == index)
            return c->slots[i].obj;
    return NULL;
}

struct object *object_cache_at(object_cache_t *c, int index, void *data) {
    if (!c || index < 0)
        return NULL;
    struct object *o = object_cache_find(c, index);
    return o ? o : cache_add(c, index, NULL, data);
}

struct object *object_cache_key(object_cache_t *c, const char *key, void *data) {
    if (!c || !key)
        return NULL;
    for (int i = 0; i < c->n; i++)
        if (c->slots[i].key && strcmp(c->slots[i].key, key) == 0)
            return c->slots[i].obj;
    return cache_add(c, -1, key, data);
}

void object_cache_set_parent(object_cache_t *c, struct object *parent) {
    if (!c || c->parent == parent)
        return;
    if (c->parent)
        object_unregister_invalidator(c->parent, cache_parent_gone, c);
    c->parent = parent;
    if (parent)
        object_register_invalidator(parent, cache_parent_gone, c);
    for (int i = 0; i < c->n; i++)
        cache_link(c, &c->slots[i]);
}

// Free entry i, moving the last one into its place.
static void cache_drop(object_cache_t *c, int i) {
    struct object_cache_slot e = c->slots[i];
    c->slots[i] = c->slots[--c->n];
    free(e.key);
    object_delete_tree(e.obj);
}

void object_cache_sweep(object_cache_t *c, bool (*live)(struct object *entry, void *ud), void *ud) {
    for (int i = 0; c && live && i < c->n;) {
        if (live(c->slots[i].obj, ud))
            i++;
        else
            cache_drop(c, i);
    }
}

void object_cache_clear(object_cache_t *c) {
    if (!c)
        return;
    while (c->n > 0)
        cache_drop(c, c->n - 1);
    free(c->slots);
    c->slots = NULL;
    c->cap = 0;
    object_cache_set_parent(c, NULL);
}

int object_entry_index(struct object *entry) {
    return entry ? entry->entry_index : -1;
}

// Single-segment descent shared by node_child (a textual segment) and
// node_child_index (an integer the caller already has). `segment` is the
// identifier for a name segment, NULL for an integer one (`ival`).
static node_t node_child_at(node_t n, const char *segment, long long ival);

node_t node_child(node_t n, const char *segment) {
    if (!segment || !*segment)
        return (node_t){0};

    // Probe for a pure-integer segment up front. Integer segments can
    // either *select an index* on a pending indexed-child member
    // (`devices[0]`, `devices.0`) or *enter* the first indexed-child
    // member of the current object (`bucket.0` shorthand for
    // `bucket.<first-indexed>.0`). They look the same syntactically.
    bool is_int = false;
    long long ival = 0;
    {
        // One integer grammar, parse_integer_literal's, the one the bracket
        // form uses, so `devices.010` and `devices[010]` select the same index
        // (strtoll base 0 would read the first as OCTAL).
        const char *q = segment;
        value_t iv = parse_integer_literal(&q);
        if (!val_is_error(&iv) && q && *q == '\0') {
            bool ok = false;
            long long v = (long long)val_as_i64(&iv, &ok);
            if (ok) {
                is_int = true;
                ival = v;
            }
        }
        value_free(&iv);
    }
    return node_child_at(n, is_int ? NULL : segment, ival);
}

node_t node_child_index(node_t n, int64_t index) {
    return node_child_at(n, NULL, (long long)index);
}

static node_t node_child_at(node_t n, const char *segment, long long ival) {
    node_t bad = (node_t){0};
    bool is_int = (segment == NULL);
    if (!n.obj)
        return bad;
    // An index has to fit the int the collection callbacks take.
    if (is_int && (ival < INT_MIN || ival > INT_MAX))
        return bad;

    // Attribute / method nodes are leaves — no further descent.
    if (n.member && n.member->kind != MK_CHILD)
        return bad;

    // Case 1: `n` is sitting on an indexed-child member with no index
    // chosen yet. An integer segment supplies that index. This is what
    // makes both `bucket.devices[0]` and `bucket.devices.0` work.
    if (member_is_collection(n.member) && n.index < 0 && is_int)
        return (node_t){.obj = n.obj, .member = n.member, .index = (int)ival};

    // Determine the "current object" we descend from. If `n` already
    // points at a fully-resolved child slot or a named-child member,
    // descend into the target object first, then resolve the segment
    // against that target.
    struct object *here = n.obj;
    if (n.member && n.member->kind == MK_CHILD) {
        if (n.member->child.collection && n.index < 0)
            return bad; // case 1 above already handled int segments
        here = n.member->child.collection ? object_entry_at(n.obj, n.member, n.index)
                                          : object_named_child(n.obj, n.member);
        if (!here)
            return bad;
    }

    // Synthetic `meta` segment.
    // Every object implicitly carries a `meta` attribute whose value is a
    // Meta node bound to it. The segment intercept lives here — after the
    // MK_CHILD descent computes the real target object, before the regular
    // member lookup — so paths like `cpu.meta`, `floppy.drives.0.meta`,
    // and bare `meta` (root) all resolve uniformly.
    if (!is_int && strcmp(segment, "meta") == 0) {
        struct object *meta = meta_node_for(here);
        if (!meta)
            return bad;
        return (node_t){.obj = meta, .member = NULL, .index = -1};
    }

    // Integer segment now means "the collection member of `here`" (a class
    // declares at most one): `bucket.0` is `bucket.<entries>.0`.
    if (is_int) {
        const member_t *m = class_collection(object_class(here));
        return m ? (node_t){.obj = here, .member = m, .index = (int)ival} : bad;
    }

    // Identifier segment → named member of here's class.
    const class_desc_t *cls = object_class(here);
    const member_t *m = class_find_member(cls, segment);
    if (m)
        return (node_t){.obj = here, .member = m, .index = -1};
    if (strcmp(segment, "count") == 0 && class_collection(cls))
        return (node_t){.obj = here, .member = &k_synth_count, .index = -1};

    // Identifier may also name a statically-attached child object the
    // class did not predeclare as a member (the root uses this — its
    // children are added via object_attach at runtime).
    struct object *child = find_attached_child(here, segment);
    if (child)
        return (node_t){.obj = child, .member = NULL, .index = -1};
    // Last, a construction parameter of the object (object_set_params_provider)
    const value_t *pv = value_map_get(object_described_params(here), segment);
    const member_t *pm = pv ? param_member(segment, pv->kind) : NULL;
    if (pm)
        return (node_t){.obj = here, .member = pm, .index = -1};
    return bad;
}

// Name-key descent into an indexed collection (`volumes["Shared"]`).  The
// integer form addresses a slot; this form asks the collection to map a stable
// name onto whichever slot currently holds it, so a script can name what it
// means instead of tracking allocation order.
node_t node_child_key(node_t n, const char *key) {
    node_t bad = (node_t){0};
    if (!n.obj || !key || !*key)
        return bad;
    // Sitting on the collection member itself, or on its container.
    const member_t *m = n.member;
    if (!m)
        m = class_collection(object_class(n.obj));
    else if (!member_is_collection(m) || n.index >= 0)
        return bad; // a resolved entry or named child is not itself a collection
    struct object *hit = object_entry_by_key(n.obj, m, key);
    return hit ? (node_t){.obj = hit, .member = NULL, .index = -1} : bad;
}

node_t object_resolve(struct object *root, const char *path) {
    node_t bad = (node_t){0};
    if (!root)
        return bad;
    node_t cur = (node_t){.obj = root, .member = NULL, .index = -1};
    if (!path || !*path)
        return cur;

    const char *p = skip_ws(path);
    while (*p) {
        // Bracket form: [INT] or ["NAME"]
        if (*p == '[') {
            p = skip_ws(p + 1);
            if (*p == '"') {
                // Name key — the collection's lookup callback resolves it.
                const char *k = p + 1;
                const char *e = strchr(k, '"');
                if (!e || *skip_ws(e + 1) != ']')
                    return bad;
                char key[128];
                size_t kn = (size_t)(e - k);
                if (kn >= sizeof(key))
                    return bad;
                memcpy(key, k, kn);
                key[kn] = '\0';
                cur = node_child_key(cur, key);
                if (!node_valid(cur))
                    return bad;
                p = skip_ws(skip_ws(e + 1) + 1);
                if (*p == '.')
                    p = skip_ws(p + 1);
                continue;
            }
            long long idx = 0;
            const char *q = parse_int(p, &idx);
            if (!q)
                return bad;
            q = skip_ws(q);
            if (*q != ']')
                return bad;
            cur = node_child_index(cur, idx);
            if (!node_valid(cur))
                return bad;
            p = skip_ws(q + 1);
            // Optional leading '.' before the next segment.
            if (*p == '.')
                p = skip_ws(p + 1);
            continue;
        }

        // Identifier or integer segment.
        if (isdigit((unsigned char)*p) || *p == '-' || *p == '+') {
            long long idx = 0;
            const char *q = parse_int(p, &idx);
            if (!q)
                return bad;
            cur = node_child_index(cur, idx);
            if (!node_valid(cur))
                return bad;
            p = skip_ws(q);
        } else {
            char ident[128];
            const char *q = parse_ident(p, ident, sizeof(ident));
            if (!q || q == p)
                return bad;
            cur = node_child(cur, ident);
            if (!node_valid(cur))
                return bad;
            p = skip_ws(q);
        }
        // Separator: '.' or '[' or end-of-path.
        if (*p == '.')
            p = skip_ws(p + 1);
        else if (*p == '[')
            continue;
        else if (*p == '\0')
            break;
        else
            return bad;
    }
    return cur;
}

// === Path printer ============================================================
//
// Walks `obj` up to the root. The root carries the substrate name
// ("emu") but doesn't appear in user-facing paths (`cpu.pc`, not
// `emu.cpu.pc`), so the recursion stops as soon as a node has no
// parent. Meta nodes are unattached (parent == NULL), so the recursion
// special-cases them: their path is `<inspected>.meta`.

void object_compute_path(struct object *obj, char *buf, size_t buf_size) {
    if (!buf || buf_size == 0)
        return;
    buf[0] = '\0';
    if (!obj)
        return;

    // Meta node: recurse on the inspected target, then append ".meta".
    if (object_class(obj) == meta_class()) {
        struct object *inspected = (struct object *)object_data(obj);
        object_compute_path(inspected, buf, buf_size);
        size_t len = strlen(buf);
        const char *suffix = (len > 0) ? ".meta" : "meta";
        size_t slen = strlen(suffix);
        if (len + slen + 1 <= buf_size) {
            memcpy(buf + len, suffix, slen + 1);
        }
        return;
    }

    // Callback-backed child (collection entry, lookup-backed named child):
    // no attached parent, but a logical one -- `<parent>.<name>`,
    // `<parent>[<index>]` or `<parent>["<key>"]`.
    struct object *parent = object_parent(obj);
    struct object *lparent = parent ? NULL : object_logical_parent(obj);
    if (lparent) {
        object_compute_path(lparent, buf, buf_size);
        size_t len = strlen(buf);
        char seg[OBJ_KEY_MAX + 8];
        const char *lname = object_logical_name(obj);
        const char *lkey = object_logical_key(obj);
        if (lname)
            snprintf(seg, sizeof(seg), "%s%s", len > 0 ? "." : "", lname);
        else if (lkey)
            snprintf(seg, sizeof(seg), "[\"%s\"]", lkey);
        else
            snprintf(seg, sizeof(seg), "[%d]", object_logical_index(obj));
        size_t slen = strlen(seg);
        if (len + slen + 1 <= buf_size)
            memcpy(buf + len, seg, slen + 1);
        return;
    }

    // Root (or detached): empty path.
    if (!parent)
        return;

    // Recurse on parent, then append "." + own name.
    object_compute_path(parent, buf, buf_size);
    size_t len = strlen(buf);
    const char *name = object_name(obj);
    if (!name || !*name)
        return;
    size_t nlen = strlen(name);
    // Skip the leading dot when the parent itself was the root (empty).
    bool need_dot = (len > 0);
    if (len + (need_dot ? 1 : 0) + nlen + 1 > buf_size)
        return;
    if (need_dot)
        buf[len++] = '.';
    memcpy(buf + len, name, nlen + 1);
}

// === Argument / setter validation ===========================================
//
// Single engine drives both: arg_decl_t (one per method param) and
// member.attr (one per attribute) project onto the same `typed_slot_t`
// view, then validate_slot() enforces kind / width / non-empty / enum
// rules with limited coercion. See docs/internals/core/object/object-model.md
// ("Typed dispatch validation").

typedef struct typed_slot {
    const char *name; // arg name; "" for attribute slots
    value_kind_t kind;
    uint8_t width; // 1/2/4/8 for VK_INT/VK_UINT range; 0 = unconstrained
    unsigned flags; // OBJ_ARG_OPTIONAL | OBJ_ARG_REST | OBJ_ARG_NONEMPTY | OBJ_ARG_STRICT_KIND
    const char *const *enum_values; // NULL-terminated; required if kind == VK_ENUM
    const value_t *default_value; // optional default for OBJ_ARG_OPTIONAL
} typed_slot_t;

typedef enum {
    VALIDATE_OK = 0, // input passes, no rewrite needed
    VALIDATE_REWRITE, // input passes after coercion; rewritten value in *out
    VALIDATE_ERR, // validation failed; message in err_buf
} validate_status_t;

// Project an arg_decl onto a slot view. Only validation_flags drive
// the validator; presentation_flags are documentation/formatting metadata
// (VFLAG_PATH is acted on after validation, by resolve_path_args).
static void slot_from_arg(typed_slot_t *out, const arg_decl_t *a) {
    out->name = a->name ? a->name : "";
    out->kind = a->kind;
    out->width = a->width;
    out->flags = a->validation_flags;
    out->enum_values = a->enum_values;
    out->default_value = a->default_value;
}

// Project an attribute member onto a slot view.
static void slot_from_attr(typed_slot_t *out, const member_t *m) {
    out->name = "";
    out->kind = m->attr.type;
    out->width = m->attr.width;
    out->flags = m->attr.validation_flags;
    out->enum_values = m->attr.enum_values;
    out->default_value = NULL;
}

// True if the value's bit pattern fits in `width` bytes interpreted under
// the value's own signedness. `width=0` and `width=10` (FPU extended) mean
// "no explicit constraint" and we treat them as 8 bytes.
static bool value_fits_width(const value_t *v, uint8_t width) {
    if (width == 0 || width >= 8 || width == 10)
        return true;
    if (v->kind == VK_INT) {
        int64_t lo = -((int64_t)1 << (8 * width - 1));
        int64_t hi = ((int64_t)1 << (8 * width - 1)) - 1;
        return v->i >= lo && v->i <= hi;
    }
    if (v->kind == VK_UINT) {
        uint64_t cap = ((uint64_t)1 << (8 * width)) - 1;
        return v->u <= cap;
    }
    return true;
}

// Reinterpret bit pattern under the target signedness, width-bytes wide.
// Mutates *out in place; assumes value_fits_width has already passed.
static void coerce_int_sign(value_t *out, value_kind_t target_kind, uint8_t width) {
    uint8_t w = width ? width : 8;
    if (out->kind == VK_INT && target_kind == VK_UINT) {
        uint64_t mask = (w >= 8) ? UINT64_MAX : (((uint64_t)1 << (8 * w)) - 1);
        out->u = (uint64_t)out->i & mask;
        out->kind = VK_UINT;
        out->width = w;
    } else if (out->kind == VK_UINT && target_kind == VK_INT) {
        if (w >= 8) {
            out->i = (int64_t)out->u;
        } else {
            uint64_t mask = ((uint64_t)1 << (8 * w)) - 1;
            uint64_t bits = out->u & mask;
            uint64_t sign = (uint64_t)1 << (8 * w - 1);
            if (bits & sign)
                out->i = (int64_t)(bits | ~mask);
            else
                out->i = (int64_t)bits;
        }
        out->kind = VK_INT;
        out->width = w;
    }
}

// Format a "{a, b, c}" list of enum values for error messages.
// Render an enum's accepted values as `{a,b,c}`, truncating with an ellipsis
// rather than running off the end of `buf`.
//
// This accumulated `off += wrote` where `wrote` is snprintf's WOULD-HAVE
// length.  Once the names exceeded the buffer, `off` grew past `buf_size`,
// the loop exited on `off < buf_size`, and the closing brace was written at
// `buf + off` -- past the end of the array -- with `buf_size - off`
// underflowing to a near-SIZE_MAX size_t.
//
// It stayed latent while the longest enum table in the tree totalled about 45
// characters against a 120-byte buffer.  Typed `log.set` arguments armed
// it: the category slot was an enum over all 62 log categories, so
// a mistyped category formatted a ~400-character list.  The first thing
// the typed method did on a bad name was overflow this.
static void format_enum_list(char *buf, size_t buf_size, const char *const *values) {
    if (!buf || buf_size == 0)
        return;
    size_t off = 0;
    bool truncated = false;

    // Reserve room for the closing "}" (and "..." when truncating).
    const size_t tail = 5; // "...}" plus the NUL
    if (buf_size <= tail) {
        buf[0] = '\0';
        return;
    }
    const size_t limit = buf_size - tail;

    buf[off++] = '{';
    for (size_t i = 0; values && values[i]; i++) {
        size_t sep = i ? 1u : 0u;
        size_t n = strlen(values[i]);
        if (off + sep + n >= limit) {
            truncated = true;
            break;
        }
        if (sep)
            buf[off++] = ',';
        memcpy(buf + off, values[i], n);
        off += n;
    }
    if (truncated) {
        memcpy(buf + off, "...", 3);
        off += 3;
    }
    buf[off++] = '}';
    buf[off] = '\0';
}

// Validate / coerce one slot. Writes a rewritten value to *out when coercion
// occurred (status VALIDATE_REWRITE). On failure, writes a one-line message
// to err_buf describing the constraint that failed (caller composes the
// final error string with method/attribute path prefix).
static validate_status_t validate_slot(const typed_slot_t *s, const value_t *in, value_t *out, char *err_buf,
                                       size_t err_size) {
    bool strict = (s->flags & OBJ_ARG_STRICT_KIND) != 0;
    bool rewrote = false;
    *out = *in;

    // `none` is a legal "unset" for a slot that says so
    if ((s->flags & OBJ_ARG_NONE_OK) && in->kind == VK_NONE)
        return VALIDATE_OK;

    // VK_ANY (and VK_NONE on an attribute, whose type has no VK_ANY: an
    // attribute that takes several kinds, rtc.time) is the "accept any
    // kind" sentinel: the body sees the value as-is
    // and does its own discrimination. Used today for slots that
    // legitimately accept multiple kinds (e.g. files.create's size
    // arg, which takes either a string label or an integer count).
    if (s->kind == VK_NONE || s->kind == VK_ANY) {
        if ((s->flags & OBJ_ARG_NONEMPTY) && in->kind == VK_STRING) {
            if (!in->s || !*in->s) {
                snprintf(err_buf, err_size, "must not be empty");
                return VALIDATE_ERR;
            }
        }
        return VALIDATE_OK;
    }

    if (in->kind != s->kind) {
        if (strict) {
            snprintf(err_buf, err_size, "must be %s, got %s", value_kind_name(s->kind), value_kind_name(in->kind));
            return VALIDATE_ERR;
        }
        // VK_INT ↔ VK_UINT with width fit + sign reinterpret.
        if ((s->kind == VK_UINT && in->kind == VK_INT) || (s->kind == VK_INT && in->kind == VK_UINT)) {
            // A script's integer is signed: into an unsigned slot it may be
            // anything from the signed minimum (-1: all ones) up to the
            // unsigned maximum (sr = 0x8000 fits two bytes).
            bool fits = value_fits_width(in, s->width);
            if (!fits && s->kind == VK_UINT && s->width && s->width < 8 && in->i >= 0)
                fits = (uint64_t)in->i <= ((uint64_t)1 << (8 * s->width)) - 1;
            if (s->width && !fits) {
                if (in->kind == VK_INT)
                    snprintf(err_buf, err_size, "= %" PRId64 " does not fit in %u byte%s", in->i, s->width,
                             s->width == 1 ? "" : "s");
                else
                    snprintf(err_buf, err_size, "= 0x%" PRIx64 " does not fit in %u byte%s", in->u, s->width,
                             s->width == 1 ? "" : "s");
                return VALIDATE_ERR;
            }
            coerce_int_sign(out, s->kind, s->width);
            rewrote = true;
        }
        // int → float
        else if (s->kind == VK_FLOAT && (in->kind == VK_INT || in->kind == VK_UINT)) {
            bool ok = false;
            double f = val_as_f64(in, &ok);
            *out = (value_t){.kind = VK_FLOAT, .width = 8, .f = f};
            rewrote = true;
        }
        // string → bool: accept the classic switch spellings. `on`/`off`/
        // `yes`/`no` stopped being reserved words, so they
        // arrive as VK_STRING from argument mode; map them here so bool slots
        // keep their old ergonomics.
        else if (s->kind == VK_BOOL && in->kind == VK_STRING) {
            const char *str = in->s ? in->s : "";
            bool bv;
            if (!val_parse_bool(str, &bv)) {
                snprintf(err_buf, err_size, "must be a boolean (true/false/on/off/yes/no), got '%.20s'", str);
                return VALIDATE_ERR;
            }
            *out = (value_t){.kind = VK_BOOL, .width = 1, .b = bv};
            rewrote = true;
        }
        // int 0/1 → bool
        else if (s->kind == VK_BOOL && (in->kind == VK_INT || in->kind == VK_UINT)) {
            int64_t v = (in->kind == VK_INT) ? in->i : (int64_t)in->u;
            if (v != 0 && v != 1) {
                snprintf(err_buf, err_size, "must be 0 or 1");
                return VALIDATE_ERR;
            }
            *out = (value_t){.kind = VK_BOOL, .width = 1, .b = (v != 0)};
            rewrote = true;
        }
        // VK_STRING → VK_ENUM lookup
        else if (s->kind == VK_ENUM && in->kind == VK_STRING) {
            if (!s->enum_values) {
                snprintf(err_buf, err_size, "enum slot has no value table");
                return VALIDATE_ERR;
            }
            const char *str = in->s ? in->s : "";
            int idx = -1;
            size_t n_table = enum_table_len(s->enum_values);
            for (size_t i = 0; i < n_table; i++) {
                if (strcmp(s->enum_values[i], str) == 0) {
                    idx = (int)i;
                    break;
                }
            }
            if (idx < 0) {
                char list_buf[120];
                format_enum_list(list_buf, sizeof(list_buf), s->enum_values);
                snprintf(err_buf, err_size, "must be one of %s, got '%.20s'", list_buf, str);
                return VALIDATE_ERR;
            }
            *out = (value_t){
                .kind = VK_ENUM, .enm = {.idx = idx, .table = s->enum_values, .n_table = n_table}
            };
            rewrote = true;
        } else {
            snprintf(err_buf, err_size, "must be %s, got %s", value_kind_name(s->kind), value_kind_name(in->kind));
            return VALIDATE_ERR;
        }
    } else {
        // Kinds match — secondary checks.
        if (s->kind == VK_ENUM && s->enum_values) {
            size_t n_table = enum_table_len(s->enum_values);
            if (in->enm.table && in->enm.table != s->enum_values) {
                // An enum built against another table (another member's
                // value passed on): its index means nothing here, its name
                // does -- re-index it by name, or refuse it
                const char *name =
                    (in->enm.idx >= 0 && (size_t)in->enm.idx < in->enm.n_table) ? in->enm.table[in->enm.idx] : NULL;
                int idx = -1;
                for (size_t i = 0; name && i < n_table; i++)
                    if (strcmp(s->enum_values[i], name) == 0)
                        idx = (int)i;
                if (idx < 0) {
                    char list_buf[100];
                    format_enum_list(list_buf, sizeof(list_buf), s->enum_values);
                    snprintf(err_buf, err_size, "must be one of %s, got '%.20s'", list_buf, name ? name : "?");
                    return VALIDATE_ERR;
                }
                *out = (value_t){
                    .kind = VK_ENUM, .enm = {.idx = idx, .table = s->enum_values, .n_table = n_table}
                };
                rewrote = true;
            } else if (out->enm.idx < 0 || (size_t)out->enm.idx >= n_table) {
                snprintf(err_buf, err_size, "enum index %d out of range", out->enm.idx);
                return VALIDATE_ERR;
            }
        }
        if ((s->kind == VK_INT || s->kind == VK_UINT) && s->width) {
            if (!value_fits_width(out, s->width)) {
                if (out->kind == VK_INT)
                    snprintf(err_buf, err_size, "= %" PRId64 " does not fit in %u byte%s", out->i, s->width,
                             s->width == 1 ? "" : "s");
                else
                    snprintf(err_buf, err_size, "= 0x%" PRIx64 " does not fit in %u byte%s", out->u, s->width,
                             s->width == 1 ? "" : "s");
                return VALIDATE_ERR;
            }
        }
        if (s->kind == VK_OBJECT && !out->obj) {
            snprintf(err_buf, err_size, "must be a non-NULL object");
            return VALIDATE_ERR;
        }
    }

    // OBJ_ARG_NONEMPTY check on VK_STRING.
    if ((s->flags & OBJ_ARG_NONEMPTY) && out->kind == VK_STRING) {
        if (!out->s || !*out->s) {
            snprintf(err_buf, err_size, "must not be empty");
            return VALIDATE_ERR;
        }
    }

    return rewrote ? VALIDATE_REWRITE : VALIDATE_OK;
}

// Build the "<path>.<member>" prefix of a method/setter error message,
// naming the member the way the user addresses it (`machine.cpu.step`), with
// the same path printer meta.path uses. A node with no path (the root, or
// one not attached to the tree) falls back to its class name.
static void format_member_path(char *buf, size_t buf_size, struct object *obj, const member_t *m) {
    char path[OBJ_PATH_MAX];
    object_compute_path(obj, path, sizeof(path));
    const class_desc_t *cls = obj ? object_class(obj) : NULL;
    const char *head = *path ? path : (cls && cls->name) ? cls->name : "";
    const char *member_name = (m && m->name) ? m->name : "";
    if (*head && *member_name)
        snprintf(buf, buf_size, "%s.%s", head, member_name);
    else if (*member_name)
        snprintf(buf, buf_size, "%s", member_name);
    else
        snprintf(buf, buf_size, "%s", head);
}

// Build a method/setter error: the "<path>.<member>" prefix followed by the
// formatted tail. The path walk happens here, on the error path only, so a
// validated call that succeeds never pays for it.
static value_t member_err(struct object *obj, const member_t *m, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static value_t member_err(struct object *obj, const member_t *m, const char *fmt, ...) {
    char prefix[256];
    format_member_path(prefix, sizeof(prefix), obj, m);
    char tail[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tail, sizeof(tail), fmt, ap); // the caller's message after the prefix
    va_end(ap);
    return val_err("%s%s", prefix, tail);
}

// Validate argv against a method's declared args[]. On success the body is
// invoked with `*out_argv` (which may alias the caller's argv if no rewrite
// was needed, or point at scratch[] otherwise). Caller owns `scratch` (a
// stack array of capacity OBJ_VALIDATE_MAX_ARGS). The framework does not
// take ownership of any heap memory in the caller's argv.
static value_t node_validate_args(struct object *obj, const member_t *m, int in_argc, const value_t *in_argv,
                                  value_t *scratch, int *out_argc, const value_t **out_argv) {
    const arg_decl_t *args = m->method.args;
    int nargs = m->method.nargs;

    // No declared args[] table → opt out of framework validation entirely
    // (the body owns argc / kind checking). object_validate_class only
    // allows this with nargs == 0; a variadic method declares an
    // OBJ_ARG_REST slot instead (root `echo` does).
    if (!args) {
        *out_argc = in_argc;
        *out_argv = in_argv;
        return val_none();
    }
    if (nargs <= 0) {
        if (in_argc != 0)
            return member_err(obj, m, ": too many arguments (got %d, want 0)", in_argc);
        *out_argc = 0;
        *out_argv = NULL;
        return val_none();
    }

    if (nargs > OBJ_VALIDATE_MAX_ARGS)
        return member_err(obj, m, ": declared arg count %d exceeds limit %d", nargs, OBJ_VALIDATE_MAX_ARGS);
    // Every given argument lands in scratch[] (a rest tail included), so the
    // count is bounded by its capacity -- refused, never clamped or overrun.
    if (in_argc > OBJ_VALIDATE_MAX_ARGS)
        return member_err(obj, m, ": too many arguments (got %d, limit %d)", in_argc, OBJ_VALIDATE_MAX_ARGS);

    // Locate the rest slot, if any (must be last per registration check).
    bool has_rest = (nargs > 0) && (args[nargs - 1].validation_flags & OBJ_ARG_REST) != 0;
    int fixed_n = has_rest ? (nargs - 1) : nargs;

    // Highest slot carrying a real value. A VK_NONE in a fixed slot is the
    // named-arg binder's "unfilled" marker (also produced by JSON null) and
    // is treated exactly like a missing trailing argument.
    int last_given = -1;
    for (int i = 0; i < in_argc; i++) {
        if (i >= fixed_n || in_argv[i].kind != VK_NONE)
            last_given = i;
    }

    // Arity check.
    for (int i = 0; i < fixed_n; i++) {
        bool missing = (i >= in_argc) || (in_argv[i].kind == VK_NONE);
        if (missing && !(args[i].validation_flags & OBJ_ARG_OPTIONAL) && !args[i].default_value) {
            return member_err(obj, m, ": missing argument '%s'", args[i].name ? args[i].name : "?");
        }
    }
    if (!has_rest && in_argc > nargs) {
        return member_err(obj, m, ": too many arguments (got %d, want %d)", in_argc, nargs);
    }

    bool any_rewrite = false;
    // Every fixed slot is materialised in scratch -- given, default-filled, or
    // VK_NONE for an optional the caller skipped -- so a body may read any
    // declared slot.  argc counts through the last slot that was given or
    // default-filled; an optional left out at the tail shortens it.
    int eff_n = 0;

    // Fixed slots.
    for (int i = 0; i < fixed_n; i++) {
        typed_slot_t s;
        slot_from_arg(&s, &args[i]);

        if (i >= in_argc || in_argv[i].kind == VK_NONE) {
            // Optional missing (or a VK_NONE hole) — fill with the default,
            // else with none.
            if (args[i].default_value) {
                scratch[i] = *args[i].default_value;
                eff_n = i + 1;
            } else if ((args[i].validation_flags & OBJ_ARG_GROUPED) && i < last_given) {
                // A grouped slot cannot be skipped alone.
                return member_err(obj, m, ": missing argument '%s'", args[i].name ? args[i].name : "?");
            } else {
                scratch[i] = val_none();
            }
            any_rewrite = true;
            continue;
        }

        char err[160];
        value_t out_v;
        validate_status_t st = validate_slot(&s, &in_argv[i], &out_v, err, sizeof(err));
        if (st == VALIDATE_ERR) {
            return member_err(obj, m, ": '%s' %s", s.name, err);
        }
        scratch[i] = (st == VALIDATE_REWRITE) ? out_v : in_argv[i];
        if (st == VALIDATE_REWRITE)
            any_rewrite = true;
        eff_n = i + 1;
    }

    // Rest slot: validate each tail item against the rest slot's kind/width/etc.
    int eff_rest_n = 0;
    if (has_rest) {
        const arg_decl_t *rest = &args[nargs - 1];
        typed_slot_t s;
        slot_from_arg(&s, rest);
        // A VK_ANY rest slot accepts any kind without coercion.
        bool accept_any = (rest->kind == VK_ANY);
        for (int i = fixed_n; i < in_argc; i++) {
            char err[160];
            value_t out_v;
            if (accept_any) {
                scratch[i] = in_argv[i];
            } else {
                validate_status_t st = validate_slot(&s, &in_argv[i], &out_v, err, sizeof(err));
                if (st == VALIDATE_ERR) {
                    return member_err(obj, m, ": rest item %d ('%s') %s", i - fixed_n, rest->name ? rest->name : "?",
                                      err);
                }
                scratch[i] = (st == VALIDATE_REWRITE) ? out_v : in_argv[i];
                if (st == VALIDATE_REWRITE)
                    any_rewrite = true;
            }
            eff_rest_n++;
        }
        eff_n = fixed_n + eff_rest_n;
    }

    *out_argv = any_rewrite ? scratch : in_argv;
    *out_argc = eff_n;
    return val_none();
}

// Validate the input value of a setter against the attribute's slot.
// Mutates *v in place: if a rewrite occurs (e.g. VK_STRING→VK_ENUM), the
// rewritten inline value replaces *v and any heap memory the original
// owned is freed.
static value_t node_validate_set(struct object *obj, const member_t *m, value_t *v) {
    typed_slot_t s;
    slot_from_attr(&s, m);

    char err[160];
    value_t out_v;
    validate_status_t st = validate_slot(&s, v, &out_v, err, sizeof(err));
    if (st == VALIDATE_ERR) {
        return member_err(obj, m, " %s", err);
    }
    if (st == VALIDATE_REWRITE) {
        // Free any heap owned by the original before swapping in the
        // inline-only rewritten value.
        value_free(v);
        *v = out_v;
    }
    return val_none();
}

// === Node operations =========================================================

#ifndef NDEBUG
// Result-kind sanity check for getters / method results / setter returns.
// VK_ERROR is always allowed (in-band error path).
static void assert_return_matches(const typed_slot_t *slot, const value_t *out, const char *site) {
    (void)site; // only the GS_ASSERTF messages read it; GS_FAST compiles them out
    if (out->kind == VK_ERROR)
        return;
    // VK_ANY declares a polymorphic result; VK_NONE reaches here only from
    // an attribute typed "any kind" (rtc.time) (node_call handles a VK_NONE
    // *result* slot itself — there it means "returns nothing"). Either way
    // there is nothing to check.
    if (slot->kind == VK_ANY || slot->kind == VK_NONE)
        return;
    // An unset OBJ_ARG_NONE_OK slot answers `none`
    if ((slot->flags & OBJ_ARG_NONE_OK) && out->kind == VK_NONE)
        return;
    // Through the project's assertion handler, which prints the message
    // with its diagnostics, rather than a bare stderr line before assert().
    GS_ASSERTF(out->kind == slot->kind, "%s: kind mismatch (declared %s, got %s)", site, value_kind_name(slot->kind),
               value_kind_name(out->kind));
    if ((slot->kind == VK_INT || slot->kind == VK_UINT) && slot->width)
        GS_ASSERTF(value_fits_width(out, slot->width), "%s: width mismatch (declared %u bytes)", site, slot->width);
    if (slot->kind == VK_ENUM && slot->enum_values && out->kind == VK_ENUM)
        GS_ASSERTF(out->enm.idx >= 0 && (size_t)out->enm.idx < enum_table_len(slot->enum_values),
                   "%s: enum index %d out of table", site, out->enm.idx);
}
#endif

value_t object_attr_get(struct object *o, const member_t *m) {
    if (!m || m->kind != MK_ATTR)
        return val_err("not an attribute");
    if (!m->attr.get)
        return val_err("attribute '%s' has no getter", m->name);
    value_t v = m->attr.get(o, m);
    // Propagate display flags from the slot's presentation_flags
    // (VFLAG_HEX/VFLAG_BIN/VFLAG_PATH) onto the
    // value so formatters see the intent without consulting the
    // descriptor separately.
    v.flags |= m->attr.presentation_flags;
#ifndef NDEBUG
    typed_slot_t slot;
    slot_from_attr(&slot, m);
    assert_return_matches(&slot, &v, "attr.get");
#endif
    return v;
}

// === Gateways ==================================================================
//
// node_get / node_set / node_call are the only way to reach guest state.
// Everything that calls them runs on the emulator thread -- a script's
// task included (job/job.h) -- so they are direct calls.

// Read what node n names: an attribute's value, a child's object, or the
// object itself
value_t node_get(node_t n) {
    if (!node_valid(n))
        return val_err("invalid node");
    if (!n.member)
        return val_obj(n.obj); // points at the object itself
    switch (n.member->kind) {
    case MK_ATTR:
        return object_attr_get(n.obj, n.member);
    case MK_METHOD:
        return val_err("'%s' is a method; use a call form", n.member->name);
    case MK_CHILD: {
        if (n.member->child.collection) {
            if (!n.member->child.collection->by_index.get)
                return val_err("indexed child '%s' has no get callback", n.member->name);
            if (n.index < 0) {
                // Index-less read of an indexed collection returns the
                // whole collection as VK_LIST of entry objects (`.entries`
                // is the data; the REPL's table formatter is the
                // presentation).
                value_t *items = NULL;
                size_t len = 0, cap = 0;
                for (int i = object_child_next(n.obj, n.member, -1); i >= 0;
                     i = object_child_next(n.obj, n.member, i)) {
                    struct object *c = object_entry_at(n.obj, n.member, i);
                    if (c && !val_list_push(&items, &len, &cap, val_obj(c))) {
                        free(items);
                        return val_err("out of memory");
                    }
                }
                return val_list(items, len);
            }
            struct object *c = object_entry_at(n.obj, n.member, n.index);
            if (!c) {
                // The user-facing path is typically `<parent>[<i>]`
                // (the resolver auto-routes a bare integer segment
                // into the collection member). Name the
                // parent object rather than the internal member name
                // so the diagnostic matches what the user typed.
                const char *parent = object_name(n.obj);
                return val_err("'%s[%d]' is empty", parent ? parent : n.member->name, n.index);
            }
            return val_obj(c);
        }
        struct object *c = object_named_child(n.obj, n.member);
        if (!c)
            return val_err("named child '%s' not present", n.member->name);
        return val_obj(c);
    }
    }
    return val_err("unknown member kind");
}

// Write attribute n (takes ownership of v)
value_t node_set(node_t n, value_t v) {
    if (!node_valid(n)) {
        value_free(&v);
        return val_err("invalid node");
    }
    if (!n.member || n.member->kind != MK_ATTR) {
        value_free(&v);
        return val_err("'%s' is not a settable attribute", n.member ? n.member->name : "(object)");
    }
    if (!n.member->attr.set) {
        value_free(&v);
        return val_err("'%s' is read-only", n.member->name);
    }
    value_t err = node_validate_set(n.obj, n.member, &v);
    if (err.kind == VK_ERROR) {
        value_free(&v);
        return err;
    }
    value_t out = n.member->attr.set(n.obj, n.member, v);
#ifndef NDEBUG
    assert((out.kind == VK_NONE || out.kind == VK_ERROR) && "setter returned a value other than VK_NONE / VK_ERROR");
#endif
    return out;
}

// Call method n with positional arguments, validated against its declaration
// What resolves a relative path argument (object_set_path_resolver), or NULL.
static object_path_resolver_fn s_path_resolver;

void object_set_path_resolver(object_path_resolver_fn fn) {
    s_path_resolver = fn;
}

// Replace each relative path among a call's validated arguments by what the
// path resolver makes of it.  A replaced slot lands in scratch[] and holds a
// string of its own, its bit set in the returned mask: the caller frees those
// after the call.
static uint32_t resolve_path_args(const member_t *m, int argc, const value_t **argv, value_t *scratch) {
    _Static_assert(OBJ_VALIDATE_MAX_ARGS <= 32, "the mask holds every argument");
    uint32_t owned = 0;
    for (int i = 0; s_path_resolver && m->method.args && i < argc && i < m->method.nargs; i++) {
        const arg_decl_t *a = &m->method.args[i];
        const value_t *v = &(*argv)[i];
        if (!(a->presentation_flags & VFLAG_PATH) || (a->validation_flags & (OBJ_ARG_OWN_PATH | OBJ_ARG_REST)) ||
            v->kind != VK_STRING || !v->s || !*v->s || *v->s == '/')
            continue;
        char *abs = s_path_resolver(v->s);
        if (!abs)
            continue;
        if (*argv != scratch) {
            memcpy(scratch, *argv, (size_t)argc * sizeof *scratch);
            *argv = scratch;
        }
        scratch[i] = val_str(abs);
        free(abs);
        owned |= 1u << i;
    }
    return owned;
}

value_t node_call(node_t n, int argc, const value_t *argv) {
    if (!node_valid(n))
        return val_err("invalid node");
    if (!n.member || n.member->kind != MK_METHOD)
        return val_err("'%s' is not a method", n.member ? n.member->name : "(object)");
    if (!n.member->method.fn)
        return val_err("method '%s' has no implementation", n.member->name);

    value_t scratch[OBJ_VALIDATE_MAX_ARGS];
    int eff_argc = argc;
    const value_t *eff_argv = argv;
    value_t err = node_validate_args(n.obj, n.member, argc, argv, scratch, &eff_argc, &eff_argv);
    if (err.kind == VK_ERROR)
        return err;

    uint32_t owned = resolve_path_args(n.member, eff_argc, &eff_argv, scratch);
    value_t out = n.member->method.fn(n.obj, n.member, eff_argc, eff_argv);
    for (int i = 0; owned; i++, owned >>= 1)
        if (owned & 1u)
            value_free(&scratch[i]);
#ifndef NDEBUG
    value_kind_t want = n.member->method.result;
    if (want == VK_ANY) {
        // Polymorphic result: the kind is the method's own business
        // (debug.mac.globals.read hands back a uint or bytes depending on
        // the width of the named global). Nothing to assert.
    } else if (want == VK_NONE) {
        assert((out.kind == VK_NONE || out.kind == VK_ERROR) && "method declared result VK_NONE but returned a value");
    } else {
        typed_slot_t result_slot = {.kind = want};
        assert_return_matches(&result_slot, &out, "method.fn");
    }
#endif
    return out;
}

// Append the method's declared fixed-argument names to buf as a
// comma-separated list (for unknown-name error messages).
static void format_declared_names(char *buf, size_t buf_size, const arg_decl_t *args, int fixed_n) {
    size_t pos = 0;
    buf[0] = '\0';
    for (int i = 0; i < fixed_n; i++) {
        const char *name = args[i].name ? args[i].name : "?";
        int wrote = snprintf(buf + pos, buf_size - pos, "%s%s", i ? ", " : "", name);
        if (wrote < 0 || (size_t)wrote >= buf_size - pos)
            break;
        pos += (size_t)wrote;
    }
}

value_t node_call_named(node_t n, int argc, const value_t *argv, int named_n, const named_arg_t *named) {
    // Positional only: the call validates its own arguments
    if (!named)
        return node_call(n, argc, argv);
    if (named_n > OBJ_BIND_MAX_ARGS)
        return val_err("too many named arguments (limit %d)", OBJ_BIND_MAX_ARGS);
    value_t bound[OBJ_BIND_MAX_ARGS];
    int bound_n = 0;
    value_t err = node_bind_args(n, argc, argv, named_n, named, bound, &bound_n);
    return val_is_error(&err) ? err : node_call(n, bound_n, bound);
}

value_t node_bind_args(node_t n, int pos_argc, const value_t *pos_argv, int named_n, const named_arg_t *named,
                       value_t *out_argv, int *out_argc) {
    if (!node_valid(n) || !n.member || n.member->kind != MK_METHOD)
        return val_err("named arguments: not a method");

    const arg_decl_t *args = n.member->method.args;
    int nargs = n.member->method.nargs;

    // Methods without a declared args[] table don't participate in named
    // binding — positional-only.
    if (!args || nargs <= 0) {
        if (named_n > 0)
            return member_err(n.obj, n.member, ": method does not declare named arguments");
        if (pos_argc > OBJ_BIND_MAX_ARGS)
            return member_err(n.obj, n.member, ": too many arguments (got %d, limit %d)", pos_argc, OBJ_BIND_MAX_ARGS);
        for (int i = 0; i < pos_argc; i++)
            out_argv[i] = pos_argv[i];
        *out_argc = pos_argc;
        return val_none();
    }

    bool has_rest = (nargs > 0) && (args[nargs - 1].validation_flags & OBJ_ARG_REST) != 0;
    int fixed_n = has_rest ? (nargs - 1) : nargs;

    if (pos_argc > OBJ_BIND_MAX_ARGS || nargs > OBJ_BIND_MAX_ARGS)
        return member_err(n.obj, n.member, ": too many arguments (limit %d)", OBJ_BIND_MAX_ARGS);

    // Positionals fill slots left to right (a positional tail beyond
    // fixed_n feeds the rest slot exactly as before).
    int out_n = pos_argc;
    for (int i = 0; i < pos_argc; i++)
        out_argv[i] = pos_argv[i];

    bool named_filled[OBJ_BIND_MAX_ARGS] = {false};
    for (int k = 0; k < named_n; k++) {
        const char *name = named[k].name ? named[k].name : "";
        int idx = -1;
        for (int i = 0; i < fixed_n; i++) {
            if (args[i].name && strcmp(args[i].name, name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            // The rest slot is positional-tail only — name it explicitly.
            if (has_rest && args[fixed_n].name && strcmp(args[fixed_n].name, name) == 0)
                return member_err(n.obj, n.member, ": argument '%s' is a rest slot and cannot be passed by name", name);
            char names[160];
            format_declared_names(names, sizeof(names), args, fixed_n);
            return member_err(n.obj, n.member, ": unknown argument '%s' (declared: %s)", name, names);
        }
        if (idx < pos_argc)
            return member_err(n.obj, n.member, ": duplicate argument '%s' (already given positionally)", name);
        if (named_filled[idx])
            return member_err(n.obj, n.member, ": duplicate argument '%s'", name);
        named_filled[idx] = true;
        out_argv[idx] = named[k].value;
        if (idx + 1 > out_n)
            out_n = idx + 1;
    }

    // Slots between the positional prefix and the highest named slot that
    // no named arg claimed become VK_NONE holes for the validator.
    for (int i = pos_argc; i < out_n; i++) {
        if (!named_filled[i])
            out_argv[i] = val_none();
    }

    *out_argc = out_n;
    return val_none();
}

// === The lifecycle over a tree =================================================

// One life-cycle pass over a tree: which hook (power_on or reset), and how
// an object's life is found
struct life_walk {
    object_life_resolve_fn resolve;
    void *ctx;
    bool power_on; // the power_on hook, else reset
};

// The life of `o` the walk calls, and its argument.
static const object_life_t *walk_life(const struct life_walk *w, struct object *o, void **self) {
    if (w->resolve)
        return w->resolve(w->ctx, o, self);
    *self = o->instance_data;
    return o->cls ? o->cls->life : NULL;
}

static void life_walk_tree(struct object *root, const struct life_walk *w);

// Walk the attached children from `c` on in attach order.  object_attach
// links a child at the head of its parent's list, so the list runs newest
// first and its tail is the first attached: recurse to the tail, then visit
// on the way back.
static void life_walk_siblings(struct object *c, const struct life_walk *w) {
    if (!c)
        return;
    life_walk_siblings(c->next_sibling, w);
    life_walk_tree(c, w);
}

// Call the walk's hook on `root`, then on the entries of its indexed
// collections (machine.scsi[1], a PCI bridge's slots: they are on the net as
// its attached children are, and what hangs beneath them too -- the Grand
// Central under the TNT's pci_bridge[0], its Cuda and RTC), then on its
// attached children in attach order, which is the build's order and so the
// same at a boot and at a restore of the same description.  Not the display
// order (object_order.h): a SYSTEM-tab renumbering must not reorder power-on
// or reset.  One walker for both hooks, so power_on reaches everything reset
// does.
static void life_walk_tree(struct object *root, const struct life_walk *w) {
    if (!root)
        return;
    const class_desc_t *cls = root->cls;
    void *self = NULL;
    const object_life_t *life = walk_life(w, root, &self);
    void (*hook)(void *) = !life ? NULL : w->power_on ? life->power_on : life->reset;
    if (hook && self)
        hook(self);
    for (size_t i = 0; cls && i < cls->n_members; i++) {
        const member_t *m = &cls->members[i];
        if (m->kind != MK_CHILD || !m->child.collection)
            continue;
        for (int k = object_child_next(root, m, -1); k >= 0; k = object_child_next(root, m, k))
            life_walk_tree(object_entry_at(root, m, k), w);
    }
    life_walk_siblings(root->first_child, w);
}

void object_power_on_tree(struct object *root, object_life_resolve_fn resolve, void *ctx) {
    struct life_walk w = {.resolve = resolve, .ctx = ctx, .power_on = true};
    life_walk_tree(root, &w);
}

void object_reset_tree(struct object *root, object_life_resolve_fn resolve, void *ctx) {
    struct life_walk w = {.resolve = resolve, .ctx = ctx, .power_on = false};
    life_walk_tree(root, &w);
}

// The object at `path` (an entry of a collection included), or NULL.
struct object *object_at_path(const char *path) {
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n))
        return NULL;
    if (!n.member)
        return n.obj;
    if (n.member->kind != MK_CHILD)
        return NULL;
    value_t v = node_get(n);
    struct object *o = v.kind == VK_OBJECT ? v.obj : NULL;
    value_free(&v);
    return o;
}
