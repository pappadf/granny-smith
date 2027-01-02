// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// card_slots.c
// What NuBus and PCI slots share (see card_slots.h).

#include "card_slots.h"

#include "card_view.h"
#include "checkpoint.h"
#include "display.h" // display_blank_raster
#include "log.h"
#include "machine_profile.h"
#include "nubus.h" // nubus_slot_decl_t: a NuBus machine's slots that take no card
#include "system_internal.h"
#include "value.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The class-table diagnostic fires while a machine is built, before any card
// object exists: it logs as the machine.
LOG_USE_CLASS(machine);

// ============================================================================
// Operations
// ============================================================================

void card_slot_register(struct config *cfg, card_slot_t *s) {
    if (!cfg || !s)
        return;
    s->cfg = cfg;
    if (s->number > 0 && s->number < MACHINE_SLOTS_MAX)
        cfg->card_slot[s->number] = s;
}

void card_slot_unregister(struct config *cfg, card_slot_t *s) {
    if (cfg && s && s->number > 0 && s->number < MACHINE_SLOTS_MAX && cfg->card_slot[s->number] == s)
        cfg->card_slot[s->number] = NULL;
}

card_slot_t *card_slot_find(struct config *cfg, int number) {
    if (!cfg || number <= 0 || number >= MACHINE_SLOTS_MAX)
        return NULL;
    return cfg->card_slot[number];
}

void card_slot_drive_irq(struct config *cfg, int number, bool level) {
    card_slot_t *s = card_slot_find(cfg, number);
    if (s)
        line_drive(&s->irq, level);
}

void card_slot_restore_irq(struct config *cfg, int number, bool level) {
    card_slot_t *s = card_slot_find(cfg, number);
    if (s)
        line_restore(&s->irq, level);
}

void card_slot_save_irq(struct config *cfg, int number, struct checkpoint *cp) {
    card_slot_t *s = cfg ? card_slot_find(cfg, number) : NULL;
    uint8_t level = s && s->irq.level ? 1 : 0;
    system_write_checkpoint_data(cp, &level, sizeof level);
}

bool card_slot_check_irq(struct checkpoint *cp, const char *path) {
    const uint64_t size = 1;
    return checkpoint_check_record_sizes(cp, path, &size, 1);
}

void card_slot_load_irq(struct config *cfg, int number, struct checkpoint *cp) {
    uint8_t level = 0;
    system_read_checkpoint_data(cp, &level, sizeof level);
    if (cfg && !checkpoint_has_error(cp))
        card_slot_restore_irq(cfg, number, level != 0);
}

// A slot's request reached its receiver: tell it which slot.
static void slot_irq_changed(void *rx, bool level) {
    card_slot_t *s = rx;
    s->irq_rx_fn(s->irq_rx, s->number, level);
}

void card_slots_connect_irq(struct config *cfg, void (*fn)(void *rx, int slot, bool level), void *rx) {
    for (int i = 1; cfg && i < MACHINE_SLOTS_MAX; i++) {
        card_slot_t *s = cfg->card_slot[i];
        if (!s)
            continue;
        s->irq_rx_fn = fn;
        s->irq_rx = rx;
        line_connect(&s->irq, fn ? slot_irq_changed : NULL, fn ? s : NULL, NULL);
    }
}

void card_views_attach(struct object *card_node, const card_view_t *views, void *data) {
    for (const card_view_t *v = views; card_node && v && v->name; v++) {
        struct object *o = object_attach_new(card_node, v->cls, data, v->name, v->label, v->order);
        if (o && v->advanced)
            object_set_category(o, M_CAT_ADVANCED);
    }
}

// The card classes named so far (see the header).
#define CARD_CLASSES_MAX 32
static class_desc_t s_card_classes[CARD_CLASSES_MAX];
static int s_n_card_classes;

const class_desc_t *card_slot_class_named(const class_desc_t *base, const char *name, const char *role,
                                          const event_decl_t *events) {
    if (!name)
        return base;
    for (int i = 0; i < s_n_card_classes; i++)
        if (s_card_classes[i].members == base->members && strcmp(s_card_classes[i].name, name) == 0)
            return &s_card_classes[i];
    if (s_n_card_classes == CARD_CLASSES_MAX) {
        LOG(0, "card class table full (%d): \"%s\" gets the base class \"%s\"", CARD_CLASSES_MAX, name, base->name);
        return base;
    }
    class_desc_t *c = &s_card_classes[s_n_card_classes++];
    *c = *base;
    c->name = name;
    c->role = role;
    c->events = events;
    return c;
}

bool card_slot_seat_valid(slot_opts_t *seat, card_entry_check_fn check, const void *slots, const char *model,
                          const char *bus, bool hex) {
    char why[256];
    if (card_slot_entry_valid(seat, seat->slot, check, slots, model, why, sizeof why))
        return true;
    char name[48];
    snprintf(name, sizeof name, hex ? "%s slot $%X" : "%s slot %d", bus, seat->slot);
    if (!why[0])
        LOG(0, "Error: the checkpoint's %s entry is malformed", name);
    else
        LOG(0, "Error: the checkpoint's %s: %s", name, why);
    return false;
}

void card_slot_destroy(void *state, struct config *cfg) {
    card_slot_unregister(cfg, state);
    free(state);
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
    return val_bool(!rec || !rec->card);
}

// One attached child of a card node: its own view (deleted with its subtree),
// or an object the engine built (left to the engine).  Collects up to
// DELETE_BATCH views per walk.
#define DELETE_BATCH 16
static void delete_view(struct object *parent, struct object *child, void *ud) {
    (void)parent;
    struct object **views = ud;
    if (object_owned_elsewhere(child))
        return;
    for (int i = 0; i < DELETE_BATCH; i++)
        if (!views[i]) {
            views[i] = child;
            return;
        }
}

void card_slot_delete_views(struct object *card_node) {
    if (!card_node)
        return;
    // Walk, delete, and walk again until no view is left: a card with more
    // views than one batch loses them all
    for (;;) {
        struct object *views[DELETE_BATCH + 1] = {0};
        object_each_attached(card_node, delete_view, views);
        if (!views[0])
            return;
        for (int i = 0; views[i]; i++)
            object_delete_tree(views[i]);
    }
}

// --- The machine's slots ------------------------------------------------------

bool card_slots_rom(struct config *cfg, int slot, const uint8_t **data, size_t *size, const char **path) {
    card_slot_t *s = card_slot_find(cfg, slot);
    *path = NULL;
    return s && s->card && s->ops && s->ops->rom && s->ops->rom(s, data, size, path);
}

// The slot whose card the monitor shows (see the header), or NULL.
static card_slot_t *display_slot(struct config *cfg) {
    for (int i = 1; cfg && i < MACHINE_SLOTS_MAX; i++) {
        card_slot_t *s = cfg->card_slot[i];
        if (s && s->card && s->ops && s->ops->holds_monitor && s->ops->holds_monitor(s))
            return s;
    }
    for (int i = 1; cfg && i < MACHINE_SLOTS_MAX; i++) {
        card_slot_t *s = cfg->card_slot[i];
        if (s && s->card && s->seat.connected && s->ops && s->ops->display)
            return s;
    }
    return NULL;
}

struct display *card_slots_display(struct config *cfg) {
    card_slot_t *s = display_slot(cfg);
    return s ? s->ops->display(s) : NULL;
}

bool card_slots_display_connected(struct config *cfg) {
    return display_slot(cfg) != NULL;
}

// One card's power cycle (see the header).
static void card_slot_power_cycle(card_slot_t *s) {
    const card_slot_ops_t *ops = s->ops;
    if (ops->power_on && ops->power_on(s))
        return;
    uint8_t *vram = NULL;
    size_t size = ops->vram ? ops->vram(s, &vram) : 0;
    if (!size || !vram)
        return; // nothing the power held
    // Registers first: the blank below paints the power-on raster
    if (ops->reset)
        ops->reset(s);
    memset(vram, 0, size);
    if (ops->display)
        display_blank_raster(ops->display(s));
}

void card_slots_power_cycle(struct config *cfg) {
    for (int i = 1; cfg && i < MACHINE_SLOTS_MAX; i++) {
        card_slot_t *s = cfg->card_slot[i];
        if (s && s->card && s->ops)
            card_slot_power_cycle(s);
    }
}
