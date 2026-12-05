// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// card_slots.c
// The slot collection NuBus and PCI share (see card_slots.h).

#include "card_slots.h"

#include "machine_profile.h" // machine_object
#include "root.h"
#include "value.h"

#include <stddef.h>
#include <string.h>

// ============================================================================
// Operations
// ============================================================================

// The `slot` container over `view` under `parent`.
static struct object *slots_container(card_slot_bus_t *b, card_slot_view_t *view, struct object *parent) {
    struct object *slots = root_attach_stub(parent, object_collection_new(b->slots_desc, view, "slot"));
    if (slots)
        object_set_label(slots, "Slots");
    return slots;
}

void card_slots_install(card_slot_bus_t *b, struct config *cfg, bool present) {
    if (!cfg || !present)
        return;
    memset(b->views, 0, sizeof b->views);
    int max = b->slots_desc->by_index.slots;
    // Where the board says which node decodes a bus's slots, they are that
    // node's, in a container per bus
    int n_views = 0;
    struct object *containers[CARD_SLOT_MAX_VIEWS] = {0};
    for (int i = 0; b->holder && i < max; i++) {
        struct object *node = object_cache_find(&b->nodes, i);
        const card_slot_t *rec = node ? object_data(node) : NULL;
        struct object *holder = rec ? b->holder(cfg, rec->bus) : NULL;
        if (!holder)
            continue;
        int v = 0;
        while (v < n_views && b->views[v].bus != rec->bus)
            v++;
        if (v == n_views) {
            if (n_views == CARD_SLOT_MAX_VIEWS)
                continue;
            b->views[v] = (card_slot_view_t){.b = b, .bus = rec->bus};
            containers[v] = slots_container(b, &b->views[v], holder);
            n_views++;
        }
    }
    if (n_views) {
        object_cache_set_parent(&b->nodes, containers[0]);
        for (int i = 0; i < max; i++) {
            struct object *node = object_cache_find(&b->nodes, i);
            const card_slot_t *rec = node ? object_data(node) : NULL;
            for (int v = 0; rec && v < n_views; v++)
                if (b->views[v].bus == rec->bus && containers[v])
                    object_set_logical_parent(node, containers[v], NULL, rec->number, NULL);
        }
        return;
    }
    // Else the glue decodes slot space: the bus node, `machine.<name>`.  It is
    // emulated hardware, so under `machine`, not a meta object
    b->views[0] = (card_slot_view_t){.b = b, .bus = -1};
    struct object *bus = root_attach_stub(machine_object(), object_new(b->bus_class, cfg, b->name));
    if (!bus)
        return;
    object_set_label(bus, b->label);
    object_set_order(bus, b->order);
    // Its `slot` container; the shared getter reaches the nodes through `b`
    struct object *slots = slots_container(b, &b->views[0], bus);
    if (slots)
        object_cache_set_parent(&b->nodes, slots);
}

struct object *card_slots_entry(struct object *self, int index) {
    const card_slot_view_t *view = (const card_slot_view_t *)object_data(self);
    const card_slot_bus_t *b = view ? view->b : NULL;
    if (!b || !b->owner || index < 0)
        return NULL;
    // A node exists for every declared slot: enumeration keys off it
    struct object *node = object_cache_find(&b->nodes, index);
    const card_slot_t *rec = node ? object_data(node) : NULL;
    if (rec && view->bus >= 0 && rec->bus != view->bus)
        return NULL; // another bus's slot
    return node;
}

void card_slots_begin(card_slot_bus_t *b, const void *owner) {
    card_slots_clear(b);
    b->owner = owner;
}

struct object *card_slot_open(card_slot_bus_t *b, card_slot_t *rec, const char *label) {
    rec->seated = false;
    struct object *slot = object_cache_at(&b->nodes, rec->number, rec);
    if (!slot)
        return NULL;
    object_set_label(slot, label ? label : "Slot");
    object_set_order(slot, rec->number);
    return slot;
}

struct object *card_slot_seat(struct object *slot, card_slot_t *rec, const class_desc_t *cls, void *card,
                              const char *label) {
    struct object *node = object_new(cls, card, "card");
    if (!node)
        return NULL;
    if (label)
        object_set_label(node, label);
    object_attach(slot, node);
    rec->seated = true;
    return node;
}

// The card classes named so far (see the header).
#define CARD_CLASSES_MAX 32
static class_desc_t g_card_classes[CARD_CLASSES_MAX];
static int g_n_card_classes;

const class_desc_t *card_slot_class_named(const class_desc_t *base, const char *name, const char *role) {
    if (!name)
        return base;
    for (int i = 0; i < g_n_card_classes; i++)
        if (g_card_classes[i].members == base->members && strcmp(g_card_classes[i].name, name) == 0)
            return &g_card_classes[i];
    if (g_n_card_classes == CARD_CLASSES_MAX)
        return base;
    class_desc_t *c = &g_card_classes[g_n_card_classes++];
    *c = *base;
    c->name = name;
    c->role = role;
    return c;
}

void card_slots_clear(card_slot_bus_t *b) {
    object_cache_clear(&b->nodes); // frees each slot node with its subtree
    b->owner = NULL;
}

bool card_slots_owned_by(const card_slot_bus_t *b, const void *owner) {
    return owner && b->owner == owner;
}

// The slot record a slot node carries.
static const card_slot_t *slot_rec(struct object *self) {
    return (const card_slot_t *)object_data(self);
}

DEF_GETTER(card_slot_attr_number) {
    const card_slot_t *rec = slot_rec(self);
    return val_int(rec ? rec->number : -1);
}

DEF_GETTER(card_slot_attr_empty) {
    const card_slot_t *rec = slot_rec(self);
    return val_bool(!rec || !rec->seated);
}
