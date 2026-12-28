// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_build.c
// The build engine (machine_build.h).

#include "machine_build.h"
#include "check_facts.h"

#include "card_slots.h" // card_slots_connect_irq
#include "checkpoint_blocks.h"
#include "gs_assert.h"
#include "host_input.h" // machine.input, a node the machine makes
#include "image_class.h" // the medium a bay's entry carries
#include "log.h"
#include "machine_profile.h" // machine_object
#include "memory.h" // g_uncached_read_cycles
#include "vbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(machine);

// The most an object path may be (as a checkpoint's index holds them)
#define BUILD_PATH_MAX 128

// One object the engine built: its node, how it is built, and what its
// construct made (the state its destroy frees).
struct machine_built {
    struct object *node;
    const class_desc_t *cls; // as emitted (a device may change its node's: a 5380 seated on a SCSI bus)
    const object_build_ops_t *ops;
    void *state;
    bool claimed; // a device's constructor claimed the node (object_claim): its delete frees it
    struct object *emitter; // the node whose children() emitted it (its parent, unless it was placed)
};

// What children() emits into: a build under a node, or a dry run under a path.
struct object_emit {
    config_t *cfg; // a build
    struct object *parent;
    char path[BUILD_PATH_MAX]; // a dry run: the parent's path
    machine_describe_fn describe;
    void *ud;
    bool made; // a dry run under an object a construct makes (object_build_ops_t.made)
};

// A child's path in a dry run: the parent's, then ".name" or ".name[index]".
// False (and an assertion) for a path the index could not hold.
static bool child_path(char *out, const char *parent, const char *name, int index) {
    char tail[64];
    int n = index >= 0 ? snprintf(tail, sizeof tail, ".%s[%d]", name, index) : snprintf(tail, sizeof tail, ".%s", name);
    size_t pl = strlen(parent);
    if (n < 0 || (size_t)n >= sizeof tail || pl + (size_t)n >= BUILD_PATH_MAX) {
        GS_ASSERTF(false, "build: the path under '%s' is too long", parent);
        return false;
    }
    memcpy(out, parent, pl);
    memcpy(out + pl, tail, (size_t)n + 1);
    return true;
}

static const char *s_failed; // why a construct failed, NULL while none has
static checkpoint_t *s_restore; // the checkpoint the build restores (NULL: a boot)
#ifndef GS_FAST
static bool s_running; // a build is in progress (checked by the asserts)
#endif

config_t *machine_build_config(void) {
    GS_ASSERTF(s_running, "machine_build_config() outside a build");
    return system_running(); // the machine being built is the running one
}

void machine_build_fail(const char *why) {
    static char reason[256];
    if (!s_failed) {
        snprintf(reason, sizeof reason, "%s", why ? why : "a construct failed");
        s_failed = reason;
    }
}

// Remember a built object, in construction order (machine_build_destroy).
// Its index in the list, or a negative errno when out of memory.
static int built_add(config_t *cfg, struct object *o, const class_desc_t *cls, const object_build_ops_t *ops,
                     struct object *emitter) {
    if (cfg->n_built == cfg->cap_built) {
        struct machine_built *p = gs_grow(cfg->built, &cfg->cap_built, (size_t)cfg->n_built + 1, sizeof *p, 64);
        if (!p)
            return -ENOMEM;
        cfg->built = p;
    }
    cfg->built[cfg->n_built] = (struct machine_built){.node = o, .cls = cls, .ops = ops, .emitter = emitter};
    return cfg->n_built++;
}

// Run `ops` over the existing node `self` with `params`: its children, its
// construct, its connect.  What the construct made is returned (NULL: it
// failed, or the class has no construct), and recorded as built entry `at`'s
// (-1: the machine node) before the connect, so the connect reaches it.
static void *build_at(config_t *cfg, int at, struct object *self, const object_build_ops_t *ops, const void *params) {
    if (ops->children) {
        struct object_emit e = {.cfg = cfg, .parent = self};
        ops->children(params, &e);
    }
    if (s_failed)
        return NULL;
    void *state = NULL;
    bool claimed = false;
    if (ops->construct) {
        // The device's constructor takes `self` as its node (object_claim)
        state = ops->construct(self, params, cfg);
        claimed = object_claimed(self);
        if (!state) {
            char why[96];
            snprintf(why, sizeof why, "'%s' could not be constructed", object_name(self));
            machine_build_fail(why);
            return NULL;
        }
    }
    if (at >= 0 && state) {
        cfg->built[at].state = state;
        // The device claimed its node (object_claim): its delete frees it.
        // The node's data is what the construct made unless the construct
        // gave it other data (object_set_data: a block that spans the board)
        cfg->built[at].claimed = claimed;
        if (!object_data(self))
            object_set_data(self, state);
    }
    if (ops->connect && !s_failed)
        ops->connect(self, cfg);
    return state;
}

static void build_object(config_t *cfg, struct object *parent, struct object *emitter, const char *name,
                         const char *collection, int index, const class_desc_t *cls, const object_build_ops_t *ops,
                         size_t params_size, const void *params) {
    if (s_failed)
        return;
    GS_ASSERTF(cls && ops, "build: class '%s' is not built by the engine", cls ? cls->name : "?");
    struct object *o = object_new(cls, NULL, collection ? collection : name);
    int at = o ? built_add(cfg, o, cls, ops, emitter) : -1;
    if (at < 0) {
        object_delete(o);
        machine_build_fail("out of memory building the machine");
        return;
    }
    object_set_owned_name(o, collection ? collection : name);
    object_set_params(o, params, params_size);
    object_set_owned_elsewhere(o); // the engine deletes it (machine_build_destroy)
    if (collection)
        machine_indexed_put(cfg, parent, collection, index, o);
    else
        object_attach(parent, o);
    build_at(cfg, at, o, ops, object_params(o));
}

// Emit one child, or describe it in a dry run.  `place`: where the family
// moves it once its own nodes exist, a path under the machine node (NULL:
// where it is built).
static void emit(struct object_emit *e, const char *place, const char *name, const char *collection, int index,
                 const class_desc_t *cls, const object_build_ops_t *ops, size_t params_size, const void *params) {
    if (e->describe) {
        struct object_emit child = {.describe = e->describe, .ud = e->ud, .made = e->made};
        char placed[BUILD_PATH_MAX];
        if (place && snprintf(placed, sizeof placed, "machine.%s", place) >= (int)sizeof placed) {
            GS_ASSERTF(false, "build: the place '%s' is too long", place);
            return;
        }
        if (!child_path(child.path, place ? placed : e->path, collection ? collection : name, collection ? index : -1))
            return;
        e->describe(e->ud, child.path, cls, ops,
                    ops && ops->life ? ops->life
                    : cls            ? cls->life
                                     : NULL,
                    params, e->made);
        if (ops && ops->children)
            ops->children(params, &child);
        if (ops && ops->made) {
            struct object_emit made = child;
            made.made = true;
            ops->made(params, &made);
        }
        return;
    }
    // A placed child is built where it ends up when that node exists already
    // (its family emitted it first); else under its emitter, for the family
    // to move once its own nodes exist
    struct object *parent = e->parent;
    if (place) {
        node_t at = object_resolve(machine_object(), place);
        if (node_valid(at) && !at.member)
            parent = at.obj;
        else if (node_valid(at) && at.member->kind == MK_CHILD && at.member->child.collection && at.index >= 0)
            parent = object_entry_at(at.obj, at.member, at.index); // an entry: pci_bridge[0]
        if (!parent)
            parent = e->parent;
    }
    build_object(e->cfg, parent, e->parent, name, collection, index, cls, ops, params_size, params);
}

void object_emit_child(struct object_emit *e, const char *name, const class_desc_t *cls, const void *params) {
    emit(e, NULL, name, NULL, -1, cls, cls ? cls->build : NULL, cls ? cls->params_size : 0, params);
}

void object_emit_entry(struct object_emit *e, const char *collection, int index, const class_desc_t *cls,
                       const void *params) {
    emit(e, NULL, NULL, collection, index, cls, cls ? cls->build : NULL, cls ? cls->params_size : 0, params);
}

void object_emit_entry_with(struct object_emit *e, const char *collection, int index, const class_desc_t *cls,
                            const object_build_ops_t *ops, size_t params_size, const void *params) {
    emit(e, NULL, NULL, collection, index, cls, ops, params_size, params);
}

void object_emit_entry_at(struct object_emit *e, const char *place, const char *collection, int index,
                          const class_desc_t *cls, const object_build_ops_t *ops, size_t params_size,
                          const void *params) {
    if (!ops) {
        ops = cls ? cls->build : NULL;
        params_size = cls ? cls->params_size : 0;
    }
    emit(e, place, NULL, collection, index, cls, ops, params_size, params);
}

void object_emit_with_at(struct object_emit *e, const char *place, const char *name, const class_desc_t *cls,
                         const object_build_ops_t *ops, size_t params_size, const void *params) {
    emit(e, place, name, NULL, -1, cls, ops, params_size, params);
}

void object_emit_with(struct object_emit *e, const char *name, const class_desc_t *cls, const object_build_ops_t *ops,
                      size_t params_size, const void *params) {
    emit(e, NULL, name, NULL, -1, cls, ops, params_size, params);
}

void object_emit_child_at(struct object_emit *e, const char *place, const char *name, const class_desc_t *cls,
                          const void *params) {
    emit(e, place, name, NULL, -1, cls, cls ? cls->build : NULL, cls ? cls->params_size : 0, params);
}

// --- The media the description carries -------------------------------------
//
// A bay's medium is a child the bay's own children() cannot know the shape
// of: its class and parameters are the description's entry "<bay>.image".
// The engine builds it from that entry once the bays exist (they are their
// controllers' entries), after the rest of the tree: the bay takes the image
// as the image object's construct opens it.

typedef void (*described_fn)(const char *path, void *ud);
struct described_walk {
    described_fn fn;
    void *ud;
};
static void described_visit(desc_node_t *n, const char *path, void *ud) {
    struct described_walk *w = ud;
    if (strcmp(desc_class(n), image_class.name) == 0)
        w->fn(path, w->ud);
}
static void described_each(const machine_desc_t *d, described_fn fn, void *ud) {
    struct described_walk w = {.fn = fn, .ud = ud};
    desc_walk(d, described_visit, &w);
}

static void build_described_one(const char *path, void *ud) {
    config_t *cfg = ud;
    if (s_failed)
        return;
    image_params_t p = {0}; // a restore: no image to adopt
    snprintf(p.path, sizeof p.path, "%s", path);
    char bay[DESC_PATH_MAX];
    snprintf(bay, sizeof bay, "%s", path);
    char *dot = strrchr(bay, '.');
    if (dot)
        *dot = '\0';
    struct object *parent = dot ? image_bay_at(bay) : NULL; // registered, shown or not
    if (!parent || !dot || strcmp(dot + 1, "image") != 0) {
        char why[DESC_PATH_MAX + 48];
        snprintf(why, sizeof why, "the medium %s is in no bay this machine has", path);
        machine_build_fail(why);
        return;
    }
    build_object(cfg, parent, parent, "image", NULL, -1, &image_class, image_class.build, sizeof p, &p);
}

struct describe_described {
    machine_describe_fn fn;
    void *ud;
};
static void describe_described_one(const char *path, void *ud) {
    struct describe_described *d = ud;
    image_params_t p = {0};
    snprintf(p.path, sizeof p.path, "%s", path);
    d->fn(d->ud, path, &image_class, image_class.build, image_class.life, &p, false);
}

struct object *machine_build_child(config_t *cfg, struct object *parent, const char *name, const class_desc_t *cls,
                                   const void *params) {
    GS_ASSERTF(!s_running, "machine_build_child while a machine is being built");
    GS_ASSERTF(cls && cls->build, "build: class '%s' is not built by the engine", cls ? cls->name : "?");
#ifndef GS_FAST
    s_running = true;
#endif
    s_failed = NULL;
    int before = cfg->n_built;
    build_object(cfg, parent, parent, name, NULL, -1, cls, cls->build, cls->params_size, params);
    struct object *node = NULL;
    if (!s_failed && cfg->n_built > before && cfg->built[before].state)
        node = cfg->built[before].node;
    else if (cfg->n_built > before) {
        if (!s_failed)
            s_failed = "its class constructs no state";
        // Nothing half-built stays: what was made goes, as an eject takes
        // it -- the same teardown as machine_destroy_child's
        for (int i = cfg->n_built - 1; i >= before; i--)
            machine_destroy_child(cfg, cfg->built[i].node);
        cfg->n_built = before;
    }
    if (s_failed)
        LOG(0, "Error: %s could not be built: %s", name, s_failed);
    s_failed = NULL;
#ifndef GS_FAST
    s_running = false;
#endif
    return node;
}

void machine_destroy_child(config_t *cfg, struct object *node) {
    for (int i = cfg->n_built - 1; node && i >= 0; i--) {
        struct machine_built *b = &cfg->built[i];
        if (b->node != node)
            continue;
        if (b->ops && b->ops->destroy && b->state)
            b->ops->destroy(b->state, cfg);
        if (!b->claimed)
            object_delete(node);
        memmove(b, b + 1, (size_t)(cfg->n_built - i - 1) * sizeof *b);
        cfg->n_built--;
        return;
    }
}

// The declaration of event `name` in class `cls`'s table (event_decl_t), or
// NULL: the class has no table, or its table does not name the event.
static const event_decl_t *class_event_decl(const class_desc_t *cls, const char *name) {
    for (const event_decl_t *d = cls ? cls->events : NULL; d && d->name; d++)
        if (strcmp(d->name, "*") == 0 || strcmp(d->name, name) == 0)
            return d;
    return NULL;
}

// A growable table of (path, class): the objects a dry run lists, looked up
// by path.
struct path_table {
    char (*paths)[BUILD_PATH_MAX];
    const class_desc_t **classes;
    int n, cap;
};

// Add one; false when it does not fit (out of memory).
static bool path_table_add(struct path_table *t, const char *path, const class_desc_t *cls) {
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 256;
        // lint-ok: grow: two parallel arrays (paths and classes) share one capacity
        char(*p)[BUILD_PATH_MAX] = realloc(t->paths, (size_t)cap * sizeof *p);
        if (p)
            t->paths = p;
        const class_desc_t **c = realloc(t->classes, (size_t)cap * sizeof *c); // lint-ok: grow: parallel array
        if (c)
            t->classes = c;
        if (!p || !c)
            return false;
        t->cap = cap;
    }
    t->classes[t->n] = cls;
    snprintf(t->paths[t->n++], BUILD_PATH_MAX, "%s", path);
    return true;
}

// What path_table_find returns when the path is not in the table.
#define PATH_TABLE_NONE (-1)

// The entry for `path`: its index, or -1.
static int path_table_find(const struct path_table *t, const char *path) {
    for (int k = 0; k < t->n; k++)
        if (strcmp(t->paths[k], path) == 0)
            return k;
    return PATH_TABLE_NONE;
}

static void path_table_free(struct path_table *t) {
    free(t->paths);
    free(t->classes);
    *t = (struct path_table){0};
}

#ifndef GS_FAST
// The debug consistency pass: the dry run lists exactly the objects the
// build made -- the same count, in the same order, each with the same class
// and path.  A children() that is not pure (it read state, or made a node
// itself) is caught here, on every build, instead of by a restore that
// validated against a list the build does not follow.
struct consistency {
    config_t *cfg;
    int at;
    bool ok;
};
static void consistency_one(void *ud, const char *path, const class_desc_t *cls, const object_build_ops_t *ops,
                            const object_life_t *life, const void *params, bool made) {
    (void)params, (void)life, (void)ops;
    struct consistency *c = ud;
    if (!c->ok || made)
        return;
    if (c->at >= c->cfg->n_built) {
        GS_ASSERTF(false, "build: the dry run lists '%s', which the build did not make", path);
        c->ok = false;
        return;
    }
    const struct machine_built *b = &c->cfg->built[c->at++];
    char built[BUILD_PATH_MAX];
    object_compute_path(b->node, built, sizeof built);
    if (b->cls != cls || strcmp(built, path) != 0) {
        GS_ASSERTF(false, "build: the dry run lists '%s' (%s) where the build made '%s' (%s)", path,
                   cls ? cls->name : "?", built, b->cls->name);
        c->ok = false;
    }
}
// Every object the dry run lists, made ones included, with its class: what
// a restore's validation finds an event's source by.
static void described_class_one(void *ud, const char *path, const class_desc_t *cls, const object_build_ops_t *ops,
                                const object_life_t *life, const void *params, bool made) {
    (void)ops, (void)life, (void)params, (void)made;
    path_table_add(ud, path, cls);
}

// Every event type the build registered is one its source's class declares,
// with the same saved bit, and a saved type's source is an object the dry run
// lists: a saved event a restore's validation could not check (no table, an
// undeclared name) is caught here, on every build.
static void consistency_events(config_t *cfg, const object_build_ops_t *family, const void *params) {
    struct path_table d = {0};
    machine_describe(family, params, cfg->desc, described_class_one, &d);
    for (int i = 0; i < scheduler_event_type_count(cfg->scheduler); i++) {
        sched_event_t ev = scheduler_event_type_at(cfg->scheduler, i);
        const char *name = scheduler_event_type_name(ev);
        char path[BUILD_PATH_MAX];
        if (!scheduler_event_source(cfg->scheduler, ev, path, sizeof path)) {
            GS_ASSERTF(!scheduler_event_type_saved(ev), "build: the saved event type '%s' has no object as its source",
                       name);
            continue;
        }
        int at = path_table_find(&d, path);
        const class_desc_t *cls = at >= 0 ? d.classes[at] : NULL;
        const event_decl_t *decl = class_event_decl(cls, name);
        // An unsaved type's source may be an object the machine makes for
        // itself (the AppleTalk peer): no checkpoint names it
        if (!cls && !scheduler_event_type_saved(ev))
            continue;
        GS_ASSERTF(cls, "build: the event '%s.%s' is of an object the dry run does not list", path, name);
        GS_ASSERTF(!cls || decl, "build: the event '%s.%s' is not in class %s's event table", path, name,
                   cls ? cls->name : "?");
        GS_ASSERTF(!decl || decl->saved == scheduler_event_type_saved(ev),
                   "build: the event '%s.%s' is registered %s, its class's table says %s", path, name,
                   scheduler_event_type_saved(ev) ? "saved" : "unsaved", decl && decl->saved ? "saved" : "unsaved");
    }
    path_table_free(&d);
}

static void consistency_pass(config_t *cfg, const object_build_ops_t *family, const void *params) {
    struct consistency c = {.cfg = cfg, .ok = true};
    machine_describe(family, params, cfg->desc, consistency_one, &c);
    consistency_events(cfg, family, params);
    GS_ASSERTF(!c.ok || c.at == cfg->n_built, "build: the build made %d objects the dry run does not list",
               cfg->n_built - c.at);
}
#endif

checkpoint_t *machine_build_restore(void) {
    return s_restore;
}

int machine_build(config_t *cfg, checkpoint_t *restore, const object_build_ops_t *family, const void *params) {
    GS_ASSERTF(!s_running, "machine_build while another machine is being built");
#ifndef GS_FAST
    s_running = true;
#endif
    s_failed = NULL;
    s_restore = restore;
    // Process-global prices a machine's board may set while it is built
    // start from nothing, so none carries over from an earlier machine
    g_uncached_read_cycles = 0;
    // The root step: the machine node exists.  A family root keeps no state:
    // its children and its connect
    GS_ASSERTF(!family->construct && !family->destroy, "build: a family root keeps no state");
    build_at(cfg, -1, machine_object(), family, params);
    // The media the description carries, each under its bay
    if (!s_failed)
        described_each(cfg->desc, build_described_one, cfg);
    // Built and connected, and nothing armed yet: the timers a machine runs
    // from power-on are its objects' power_on's (a restored machine's are the
    // checkpoint's queue)
    if (!s_failed)
        scheduler_queue_idle(cfg->scheduler, "the machine is built");
    // A new machine powers on once it is built and connected: each object's
    // volatile state, in construction order (a power_on writes only its own
    // object's state and drives no line, so the order is not load-bearing).
    // Its build operations' power_on where they carry one (called with what
    // its construct made), else its class's.
    for (int i = 0; !restore && !s_failed && i < cfg->n_built; i++) {
        const struct machine_built *b = &cfg->built[i];
        struct object *o = b->node;
        const class_desc_t *cls = o ? object_class(o) : NULL;
        if (b->ops && b->ops->life && b->ops->life->power_on) {
            if (b->state)
                b->ops->life->power_on(b->state);
        } else if (cls && cls->life && cls->life->power_on && object_data(o)) {
            cls->life->power_on(object_data(o));
        }
    }
#ifndef GS_FAST
    if (!s_failed)
        consistency_pass(cfg, family, params);
#endif
    int rc = 0;
    if (s_failed) {
        LOG(0, "Error: the machine could not be built: %s", s_failed);
        rc = -1;
    }
#ifndef GS_FAST
    s_running = false;
#endif
    s_failed = NULL;
    s_restore = NULL;
    return rc;
}

bool machine_build_describe(config_t *cfg) {
    for (int i = 0; i < cfg->n_built; i++) {
        struct object *o = cfg->built[i].node;
        char path[BUILD_PATH_MAX];
        object_compute_path(o, path, sizeof path);
        desc_node_t *n = path[0] ? desc_ensure(cfg->desc, path) : NULL;
        if (!n)
            return false;
        const class_desc_t *cls = object_class(o);
        desc_set_class(n, cls && cls->name ? cls->name : "");
        const object_build_ops_t *ops = cfg->built[i].ops;
        if (ops && ops->fields)
            params_put(n, ops->fields, ops->n_fields, object_params(o));
    }
    return true;
}

// --- The machine's blocks ---------------------------------------------------

// The life that saves object `o`'s block (checkpoint_blocks.h): the build
// operations' where they carry one (a shared class's object, called with what
// its construct made), else its class's, called with its data.
const object_life_t *machine_object_life(void *ctx, struct object *o, void **self) {
    config_t *cfg = ctx;
    for (int i = 0; i < cfg->n_built; i++) {
        const struct machine_built *b = &cfg->built[i];
        if (b->node == o && b->ops && b->ops->life) {
            *self = b->state;
            return b->ops->life;
        }
    }
    const class_desc_t *cls = object_class(o);
    *self = object_data(o);
    return cls ? cls->life : NULL;
}

void machine_save_blocks(config_t *cfg, checkpoint_t *cp) {
    checkpoint_blocks_save(machine_object(), cp, machine_object_life, cfg);
}

void machine_load_blocks(config_t *cfg, checkpoint_t *cp) {
    checkpoint_blocks_load(machine_object(), cp, machine_object_life, cfg);
}

// --- Event sources ----------------------------------------------------------

struct source_find {
    config_t *cfg;
    const void *source;
    bool built; // match what a construct made, else an object's data
    struct object *hit;
};

// The first object, in the walk's order, whose data (or built state) is the
// source.
static bool source_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    struct source_find *f = ud;
    if (f->hit)
        return false;
    if (f->built ? machine_built_state(f->cfg, o) == f->source : object_data(o) == f->source) {
        f->hit = o;
        return false;
    }
    return true;
}

bool machine_source_key(void *ctx, void *source, char *buf, size_t size) {
    struct source_find f = {.cfg = ctx, .source = source};
    if (!f.cfg || !source)
        return false;
    // An object whose data the source is, else one whose construct made it
    // (a node whose data is another's: a controller node that is its chip)
    object_walk(machine_object(), &(object_visitor_t){.object = source_visit}, &f);
    f.built = true;
    if (!f.hit)
        object_walk(machine_object(), &(object_visitor_t){.object = source_visit}, &f);
    if (!f.hit)
        return false;
    object_compute_path(f.hit, buf, size);
    return buf[0] != '\0';
}

void *machine_built_state(config_t *cfg, struct object *node) {
    for (int i = 0; node && i < cfg->n_built; i++)
        if (cfg->built[i].node == node)
            return cfg->built[i].state;
    return NULL;
}

struct object *machine_built_node(config_t *cfg, struct object *parent, const char *name) {
    for (int i = 0; parent && i < cfg->n_built; i++) {
        struct object *o = cfg->built[i].node;
        if (o && (object_parent(o) == parent || cfg->built[i].emitter == parent) && strcmp(object_name(o), name) == 0)
            return o;
    }
    return NULL;
}

void *machine_built_child(config_t *cfg, struct object *parent, const char *name) {
    return machine_built_state(cfg, machine_built_node(cfg, parent, name));
}

void machine_build_destroy(config_t *cfg) {
    // Nothing is called through a connection while the machine is destroyed:
    // a card's teardown drives no request into a board already freed
    card_slots_connect_irq(cfg, NULL, NULL);
    // The objects in the reverse of the order they were made: an object is
    // made before its children, so their destroy runs before its own, and
    // the infrastructure (memory, CPU, scheduler) built first goes last.
    // A class's destroy frees what its construct made; a device's delete
    // frees the node it claimed too, and the engine deletes the rest.
    for (int i = cfg->n_built - 1; i >= 0; i--) {
        struct machine_built *b = &cfg->built[i];
        if (b->ops && b->ops->destroy && b->state) {
            b->ops->destroy(b->state, cfg);
            if (b->claimed)
                b->node = NULL; // the device's delete freed the node it claimed
        }
    }
    for (int i = cfg->n_built - 1; i >= 0; i--)
        object_delete(cfg->built[i].node);
    free(cfg->built);
    cfg->built = NULL;
    cfg->n_built = cfg->cap_built = 0;
}

void machine_describe(const object_build_ops_t *family, const void *params, const machine_desc_t *desc,
                      machine_describe_fn fn, void *ud) {
    if (!family || !family->children)
        return;
    struct object_emit e = {.describe = fn, .ud = ud};
    snprintf(e.path, sizeof e.path, "machine");
    family->children(params, &e);
    if (family->made) {
        struct object_emit m = e;
        m.made = true;
        family->made(params, &m);
    }
    // The nodes the machine makes itself that are event sources
    char input[BUILD_PATH_MAX];
    snprintf(input, sizeof input, "machine.input");
    fn(ud, input, &host_input_class, NULL, NULL, NULL, true);
    struct describe_described d = {.fn = fn, .ud = ud};
    described_each(desc, describe_described_one, &d);
}

// --- Validation (machine_validate) ------------------------------------------

#define VALIDATE_INVARIANTS_MAX 32

struct validate {
    checkpoint_t *cp;
    const machine_desc_t *desc;
    bool ok;
    check_facts_t *facts;
    // The invariants of the classes the description builds, each once
    const check_invariant_t *invariants[VALIDATE_INVARIANTS_MAX];
    int n_invariants;
    // Every object the description makes, by path: what the index may name;
    // and its class (what the events its queue holds are checked against)
    struct path_table paths;
};

static void validate_note_path(struct validate *v, const char *path, const class_desc_t *cls) {
    if (!path_table_add(&v->paths, path, cls))
        v->ok = false;
}

// The pending events the scheduler's check found ("event:<name>" facts, by
// source path) against their sources' classes' tables: one whose source is
// no object of the machine, one its class does not declare, or one its
// class declares unsaved is a file no save writes.
static void validate_events(struct validate *v) {
    for (int i = 0; i < check_facts_count(v->facts); i++) {
        const char *name = check_fact_name_at(v->facts, i);
        if (strncmp(name, "event:", 6) != 0)
            continue;
        name += 6;
        const char *src = check_fact_path_at(v->facts, i);
        int at = path_table_find(&v->paths, src);
        const class_desc_t *cls = at >= 0 ? v->paths.classes[at] : NULL;
        const event_decl_t *d = class_event_decl(cls, name);
        if (!d || !d->saved) {
            LOG(0, "Error: the checkpoint holds a pending '%s.%s' event, %s", src, name,
                !cls ? "of no object of the machine it describes"
                : d  ? "a type no checkpoint carries"
                     : "which its object never posts");
            v->ok = false;
        }
    }
}

// One object a build would make: a class that saves a block must find its
// block in the index, and the block must be one the class can read (its
// check, which may emit facts for the invariants across blocks).
static void validate_one(void *ud, const char *path, const class_desc_t *cls, const object_build_ops_t *ops,
                         const object_life_t *life, const void *params, bool made) {
    struct validate *v = ud;
    validate_note_path(v, path, cls);
    // The entry holds the parameters the object's parent gives it
    const char *field = NULL;
    if (ops && ops->fields && !params_match(desc_find(v->desc, path), ops->fields, ops->n_fields, params, &field)) {
        LOG(0, "Error: the description's entry '%s' does not hold the parameters its machine gives it ('%s')", path,
            field ? field : "?");
        v->ok = false;
    }
    for (const check_invariant_t *inv = life ? life->invariants : NULL; inv && inv->holds; inv++) {
        bool seen = false;
        for (int i = 0; i < v->n_invariants && !seen; i++)
            seen = v->invariants[i] == inv;
        if (seen)
            continue;
        if (v->n_invariants >= VALIDATE_INVARIANTS_MAX) {
            // An invariant left out would not be checked: fail instead
            LOG(0, "Error: more than %d cross-block invariants; the validation cannot check them all",
                VALIDATE_INVARIANTS_MAX);
            v->ok = false;
            break;
        }
        v->invariants[v->n_invariants++] = inv;
    }
    // An object whose block depends on what it holds (a writable medium's
    // image) is checked when the file has its block; one a construct makes
    // (what it holds is its owner's to say) as it loads
    if (!life || !life->save || !life->load || made)
        return;
    if (life->has_block) {
        if (life->check && checkpoint_part_peek(v->cp, path) && !life->check(params, v->cp, path, v->facts)) {
            LOG(0, "Error: the checkpoint's block '%s' cannot be read into a %s", path, cls->name);
            v->ok = false;
        }
        return;
    }
    if (!checkpoint_has_part(v->cp, path)) {
        LOG(0, "Error: the checkpoint has no block for '%s', which the machine it describes has", path);
        v->ok = false;
        return;
    }
    if (life->check && (!checkpoint_part_peek(v->cp, path) || !life->check(params, v->cp, path, v->facts))) {
        LOG(0, "Error: the checkpoint's block '%s' cannot be read into a %s", path, cls->name);
        v->ok = false;
    }
}

bool machine_validate(checkpoint_t *cp, const object_build_ops_t *family, const void *params,
                      const machine_desc_t *desc) {
    struct validate v = {.cp = cp, .desc = desc, .ok = true, .facts = check_facts_new()};
    if (!v.facts)
        return false;
    machine_describe(family, params, desc, validate_one, &v);
    // The objects the description implies are exactly the paths in the
    // index: a block for an object it does not make is a file of another
    // machine, or a damaged one
    for (uint32_t i = 0; i < checkpoint_part_count(cp); i++) {
        const char *part = checkpoint_part_name(cp, i);
        if (path_table_find(&v.paths, part) < 0) {
            LOG(0, "Error: the checkpoint's block '%s' belongs to no object of the machine it describes", part);
            v.ok = false;
        }
    }
    // Every pending event against its source's class's event table
    if (v.ok)
        validate_events(&v);
    // Every invariant across blocks, over the facts the checks emitted
    for (int i = 0; v.ok && i < v.n_invariants; i++) {
        char why[256] = "";
        if (!v.invariants[i]->holds(v.facts, why, sizeof why)) {
            LOG(0, "Error: the checkpoint breaks the invariant '%s': %s", v.invariants[i]->name, why);
            v.ok = false;
        }
    }
    check_facts_free(v.facts);
    path_table_free(&v.paths);
    return v.ok && !checkpoint_has_error(cp);
}

// --- Finding an object by role ---------------------------------------------

struct find_role {
    const char *role;
    int skip;
    struct object *hit;
};

// One node of the walk (object_walk, as `find` walks): stop at the hit.
static bool find_role_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    struct find_role *f = ud;
    if (f->hit)
        return false;
    if ((object_category(o) & M_CAT_MASK) == M_CAT_INTERNAL)
        return false;
    const class_desc_t *cls = object_class(o);
    if (cls && cls->role && strcmp(cls->role, f->role) == 0 && f->skip-- == 0) {
        f->hit = o;
        return false;
    }
    return true;
}

// The lookups made since the tree last changed: a role is asked for on every
// rendered frame (the built-in display) and on every host input event, and
// each lookup is a walk of the whole tree.  Valid while the object tree's
// generation is the one recorded; a miss is cached too.
#define ROLE_CACHE_MAX 16
static struct {
    uint64_t gen;
    int n;
    struct {
        char role[32];
        int nth;
        struct object *hit;
    } e[ROLE_CACHE_MAX];
} s_role_cache;

struct object *machine_find_role_node(const char *role, int nth) {
    if (!role || nth < 0)
        return NULL;
    uint64_t gen = object_tree_generation();
    if (s_role_cache.gen != gen) {
        s_role_cache.gen = gen;
        s_role_cache.n = 0;
    }
    for (int i = 0; i < s_role_cache.n; i++)
        if (s_role_cache.e[i].nth == nth && strcmp(s_role_cache.e[i].role, role) == 0)
            return s_role_cache.e[i].hit;
    struct find_role f = {.role = role, .skip = nth};
    const object_visitor_t v = {.object = find_role_visit};
    object_walk(machine_object(), &v, &f);
    // A walk changes nothing, so the generation still holds
    if (s_role_cache.n < ROLE_CACHE_MAX && strlen(role) < sizeof s_role_cache.e[0].role) {
        int i = s_role_cache.n++;
        snprintf(s_role_cache.e[i].role, sizeof s_role_cache.e[i].role, "%s", role);
        s_role_cache.e[i].nth = nth;
        s_role_cache.e[i].hit = f.hit;
    }
    return f.hit;
}

void *machine_find_role(const char *role, int nth) {
    struct object *o = machine_find_role_node(role, nth);
    return o ? object_data(o) : NULL;
}

// === Indexed nodes ===========================================================

// Entry `index` of an indexed node.
static struct object *machine_indexed_get(struct object *self, int index) {
    struct machine_indexed *x = object_data(self);
    if (!x || index < 0 || index >= (int)(sizeof x->entry / sizeof x->entry[0]))
        return NULL;
    return x->entry[index];
}

// What an indexed node's entries are: any chip's node.
static const class_desc_t machine_indexed_entry_class = {
    .name = "node",
    .doc = "A chip's node",
};

static const collection_desc_t machine_indexed_entries = {
    .entry = &machine_indexed_entry_class,
    .by_index = {.get = machine_indexed_get, .slots = 16},
};

static const member_t machine_indexed_members[] = {
    OBJ_ENTRIES(&machine_indexed_entries, NULL),
};

static const class_desc_t machine_indexed_class = {
    .name = "indexed",
    .doc = "Nodes of one role, by index",
    .members = machine_indexed_members,
    .n_members = 1,
};

// The indexed node `name` under `parent` (see the header).
struct object *machine_indexed_node(config_t *cfg, struct object *parent, const char *name) {
    if (!parent)
        return NULL;
    for (int i = 0; i < cfg->n_indexed; i++) {
        struct object *o = cfg->indexed[i].node;
        if (o && object_parent(o) == parent && strcmp(object_name(o), name) == 0)
            return o;
    }
    if (cfg->n_indexed >= (int)(sizeof cfg->indexed / sizeof cfg->indexed[0])) {
        // A fixed table (system_internal.h): one more indexed node fails the
        // build rather than writing past it
        machine_build_fail("too many indexed nodes");
        return NULL;
    }
    struct machine_indexed *x = &cfg->indexed[cfg->n_indexed++];
    x->node = object_new(&machine_indexed_class, x, name);
    if (x->node) {
        object_set_owned_elsewhere(x->node); // the machine deletes it (machine_indexed_destroy)
        object_attach(parent, x->node);
    }
    return x->node;
}

// Move a node to an entry of an indexed node (see the header).
void machine_indexed_put(config_t *cfg, struct object *parent, const char *name, int index, struct object *node) {
    struct object *coll = machine_indexed_node(cfg, parent, name);
    struct machine_indexed *x = coll ? object_data(coll) : NULL;
    if (!x || !node)
        return;
    if (index < 0 || index >= (int)(sizeof x->entry / sizeof x->entry[0])) {
        machine_build_fail("an indexed entry's index is out of range");
        return;
    }
    if (object_parent(node))
        object_detach(node);
    object_set_owned_elsewhere(node); // its maker still deletes it
    x->entry[index] = node;
    object_set_logical_parent(node, coll, NULL, index, NULL);
}

// An indexed node's entry (see the header).
struct object *machine_indexed_entry(config_t *cfg, struct object *parent, const char *name, int index) {
    struct object *coll = machine_indexed_node(cfg, parent, name);
    return coll ? machine_indexed_get(coll, index) : NULL;
}

// Move a node the shared code made to its canonical place (see the header).
void machine_node_move(struct object *node, struct object *parent, const char *name) {
    if (!node || !parent)
        return;
    object_detach(node);
    if (name)
        object_set_name(node, name);
    object_set_owned_elsewhere(node); // its maker still deletes it
    object_attach(parent, node);
}
