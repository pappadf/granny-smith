// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// nubus_class.c
// The NuBus slots and cards as objects of the machine, the `nubus` object
// that holds them where the board's glue decodes slot space, and
// nubus_cards_list() behind catalog.nubus_cards.
//
// A slot is an entry `slot[N]` (class nubus_slot) of the object that decodes
// slot space -- `machine.nubus`, or the board's NuBus bridge -- one per slot
// that takes a card (a socket or a built-in), `empty` with no `card` child
// when nothing is seated.  The card is the slot's `card` child, an object of
// its kind's class (the kind's class_name, or its id), which the slot's
// children() declares from its seat.  The card's construct seats its
// declaration ROM and builds the card; its views are the shared `framebuffer`
// node, `declrom`, `clut`, `mode`, and those its kind declares (views).  Its
// block is the card's state; its reset is NuBus /RESET.

#include "card.h"
#include "card_registry.h"
#include "card_slots.h"
#include "card_view.h"
#include "declrom.h"
#include "description.h"
#include "display.h"
#include "display_class.h"
#include "log.h"
#include "machine_profile.h"
#include "nubus.h"
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "scheduler.h"
#include "system_internal.h"
#include "value.h"
#include "vrom.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(nubus_slot, .role = "nubus_slot");

#define NUBUS_OBJ_SLOTS 16 // slot index space ($0..$F); cards seat in $9..$E

// Every registered card-driver id, as VK_LIST<VK_STRING> (catalog.nubus_cards).
// The config dialog populates the per-slot card-type dropdown from it
// without baking the list into the JS.
value_t nubus_cards_list(void) {
    return card_registry_list((const void *const *)nubus_card_registry(), "catalog.nubus_cards");
}

// Does any registered card offer this "monitor_Nbpp" id?  Asked of the
// REGISTRY rather than of three named cards: every display kind carries its
// own catalogue in `.monitors`, and nubus_monitor_mode_lookup answers the same
// question against any of them.  The named-card version meant core knew which
// display cards exist -- and silently gave the wrong answer for a fourth.
static bool video_mode_id_known(const char *id) {
    for (const nubus_card_kind_t *const *k = nubus_card_registry(); k && *k; k++)
        if (nubus_monitor_mode_lookup((*k)->monitors, id, NULL, NULL))
            return true;
    return false;
}

// Exported for boot-document validation (machine.boot video_mode=).
bool nubus_video_mode_known(const char *id) {
    return video_mode_id_known(id);
}

// A card object's state.  The card comes first, so the card node's data and
// its views' (the kinds' own included) read as the nubus_card_t.
typedef struct nubus_card_obj {
    nubus_card_t card;
    slot_opts_t seat; // what it was built from
    struct object *node;
    struct object *fb; // framebuffer
    display_fb_node_t fb_node; // instance data for the shared framebuffer class
    char label[96]; // the card node's label (borrowed by the object)
} nubus_card_obj_t;

// A slot object's state: its record (card_slots.h) and its declaration.
typedef struct nubus_slot_obj {
    card_slot_t rec;
    const nubus_slot_decl_t *decl;
    nubus_card_obj_t *card;
    config_t *cfg;
} nubus_slot_obj_t;
// card_slot_destroy frees the state through its record
_Static_assert(offsetof(nubus_slot_obj_t, rec) == 0, "a slot's record leads its state");

// What a slot is built from: its plan (nubus_plan_slots), and on a restore
// the ROM its card ran, as the description carried it.
typedef struct nubus_slot_params {
    nubus_slot_plan_t plan;
    rom_image_t rom;
    bool definite;
} nubus_slot_params_t;

// What a card is built from.
typedef struct nubus_card_params {
    const nubus_card_kind_t *kind;
    const nubus_slot_decl_t *decl;
    slot_opts_t seat;
    rom_image_t rom;
} nubus_card_params_t;

static nubus_card_t *node_card(struct object *self) {
    return (nubus_card_t *)object_data(self);
}
static display_t *node_disp(struct object *self) {
    nubus_card_t *c = node_card(self);
    return (c && c->ops && c->ops->display) ? c->ops->display(c) : NULL;
}

// --- framebuffer node -------------------------------------------------------
// The node itself is display_class.c's, shared with every other display
// source so `machine.screen.source` means the same thing on either bus and on
// the built-in chips.  All this side supplies is how to reach a card's live
// descriptor and where its framebuffer sits.
static display_t *nubus_fb_resolve(void *owner) {
    nubus_card_t *c = (nubus_card_t *)owner;
    return (c && c->ops && c->ops->display) ? c->ops->display(c) : NULL;
}
static uint64_t nubus_fb_base(void *owner) {
    nubus_card_t *c = (nubus_card_t *)owner;
    return (c && c->ops && c->ops->fb_base) ? c->ops->fb_base(c) : 0;
}

// --- declrom node -----------------------------------------------------------
static DEF_GETTER(declrom_attr_size) {
    nubus_card_t *c = node_card(self);
    return val_uint(4, c ? (uint64_t)c->declrom_size : 0);
}
static DEF_GETTER(declrom_attr_present) {
    nubus_card_t *c = node_card(self);
    return val_bool(c && c->declrom && c->declrom_size > 0);
}
static DEF_GETTER(declrom_attr_path) {
    nubus_card_t *c = node_card(self);
    return val_str(c && c->rom_path ? c->rom_path : "");
}
static DEF_GETTER(declrom_attr_crc) {
    nubus_card_t *c = node_card(self);
    return val_uint(4, c ? c->rom_crc : 0);
}
static const member_t declrom_members[] = {
    {.kind = MK_ATTR,
     .name = "path",
     .doc = "The file the declaration ROM was loaded from; \"builtin:<card>\" for a generated one",
     .attr = {.type = VK_STRING, .get = declrom_attr_path}                              },
    {.kind = MK_ATTR,
     .name = "crc",
     .doc = "The declaration ROM's Format-Block CRC: which revision the card runs",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = declrom_attr_crc}},
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "Declaration ROM size in bytes (bus-space, byte-lane expanded)",
     .attr = {.type = VK_UINT, .get = declrom_attr_size}                                },
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True if a declaration ROM is loaded",
     .attr = {.type = VK_BOOL, .get = declrom_attr_present}                             },
};
static const class_desc_t nubus_declrom_class = {.name = "nubus_declrom",
                                                 .members = declrom_members,
                                                 .n_members = sizeof(declrom_members) / sizeof(declrom_members[0])};

// --- clut node --------------------------------------------------------------
static DEF_GETTER(clut_attr_len) {
    display_t *d = node_disp(self);
    return val_int(d ? (int)d->clut_len : 0);
}
static const member_t clut_members[] = {
    {.kind = MK_ATTR,
     .name = "len",
     .doc = "Number of palette entries",
     .attr = {.type = VK_INT, .get = clut_attr_len}},
};
static const class_desc_t nubus_clut_class = {
    .name = "clut", .members = clut_members, .n_members = sizeof(clut_members) / sizeof(clut_members[0])};

// --- mode node (current monitor / depth) ------------------------------------
// Same numbers as the framebuffer node, under the card's own `mode` child --
// this one carries the CARD as instance data, so it reads the descriptor
// through node_disp rather than through a display_fb_node_t.
static DEF_GETTER(mode_attr_width) {
    display_t *d = node_disp(self);
    return val_int(d ? (int)d->width : 0);
}
static DEF_GETTER(mode_attr_height) {
    display_t *d = node_disp(self);
    return val_int(d ? (int)d->height : 0);
}
static DEF_GETTER(mode_attr_depth) {
    display_t *d = node_disp(self);
    return val_int(d ? (int)display_bpp(d->format) : 0);
}
static DEF_GETTER(mode_attr_format) {
    display_t *d = node_disp(self);
    return val_str(d ? display_format_name(d->format) : "");
}
static const member_t mode_members[] = {
    {.kind = MK_ATTR,
     .name = "width",
     .doc = "Current monitor width in pixels",
     .attr = {.type = VK_INT, .get = mode_attr_width}    },
    {.kind = MK_ATTR,
     .name = "height",
     .doc = "Current monitor height in pixels",
     .attr = {.type = VK_INT, .get = mode_attr_height}   },
    {.kind = MK_ATTR,
     .name = "depth",
     .doc = "Current pixel depth (bpp)",
     .attr = {.type = VK_INT, .get = mode_attr_depth}    },
    {.kind = MK_ATTR,
     .name = "format",
     .doc = "Current pixel encoding",
     .attr = {.type = VK_STRING, .get = mode_attr_format}},
};
static const class_desc_t nubus_mode_class = {
    .name = "mode", .members = mode_members, .n_members = sizeof(mode_members) / sizeof(mode_members[0])};

// --- card node --------------------------------------------------------------
static nubus_card_obj_t *node_obj(struct object *self) {
    return (nubus_card_obj_t *)object_data(self);
}
// The card's display name, and which declaration ROM it runs.
static void card_label(const nubus_card_t *c, char *buf, size_t len) {
    const nubus_card_kind_t *k = c ? c->kind : NULL;
    snprintf(buf, len, "%s%s", k && k->display_name ? k->display_name : "Card",
             c && c->substitute ? " (substitute ROM)" : "");
}
static DEF_GETTER(card_attr_name) {
    char name[96];
    card_label(node_card(self), name, sizeof name);
    return val_str(name);
}
static DEF_GETTER(card_attr_substitute) {
    nubus_card_t *c = node_card(self);
    return val_bool(c && c->substitute);
}
static DEF_GETTER(card_attr_monitor) {
    nubus_card_obj_t *o = node_obj(self);
    return val_str(o ? o->seat.monitor : "");
}
static DEF_GETTER(card_attr_sense) {
    nubus_card_obj_t *o = node_obj(self);
    return val_uint(1, o ? o->seat.sense : MACHINE_SENSE_NONE);
}
static DEF_GETTER(card_attr_slot) {
    nubus_card_t *c = node_card(self);
    return val_int(c ? c->slot : -1);
}
static DEF_GETTER(card_attr_id) {
    nubus_card_t *c = node_card(self);
    return val_str(c && c->kind && c->kind->id ? c->kind->id : "");
}
static const member_t card_members[] = {
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Card kind id (catalog.nubus_cards)",
     .attr = {.type = VK_STRING, .get = card_attr_id}                                                                                      },
    {.kind = MK_ATTR, .name = "name", .doc = "Card display name",                        .attr = {.type = VK_STRING, .get = card_attr_name}},
    {.kind = MK_ATTR,
     .name = "substitute",
     .doc = "Runs the emulator's substitute declaration ROM instead of Apple's",
     .attr = {.type = VK_BOOL, .get = card_attr_substitute}                                                                                },
    {.kind = MK_ATTR,
     .name = "monitor",
     .doc = "The monitor on the card's connector: one of its monitor rows, or \"none\"",
     .attr = {.type = VK_STRING, .get = card_attr_monitor}                                                                                 },
    {.kind = MK_ATTR,
     .name = "sense",
     .doc = "The code the connector's monitor-sense lines read (7: nothing connected)",
     .attr = {.type = VK_UINT, .get = card_attr_sense}                                                                                     },
    {.kind = MK_ATTR,
     .name = "slot",
     .doc = "NuBus slot number ($9..$E)",
     .attr = {.type = VK_INT, .presentation_flags = VFLAG_HEX, .get = card_attr_slot}                                                      },
};

// The card's block: its own state, loaded over the card as built.
// The card's block: its slot's interrupt request (card_slot_save_irq), which
// a load puts back without telling the receiver, then its own state -- which
// the card's check reads to the end of the block.
static void card_save(void *self, checkpoint_t *cp) {
    nubus_card_t *card = self;
    card_slot_save_irq(card->cfg, card->slot, cp);
    if (card->ops && card->ops->checkpoint_save)
        card->ops->checkpoint_save(card, cp);
}
static void card_load(void *self, checkpoint_t *cp) {
    nubus_card_t *card = self;
    card_slot_load_irq(card->cfg, card->slot, cp);
    if (card->ops && card->ops->checkpoint_restore)
        card->ops->checkpoint_restore(card, cp);
}

// NuBus /RESET: the card's externally-visible registers to power-on.
static void card_reset(void *self) {
    nubus_card_t *card = self;
    if (card->ops && card->ops->reset)
        card->ops->reset(card, card->cfg);
}

// Pure: a card's block, of the kind its entry seats: what its own check reads.
static bool card_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)facts;
    const nubus_card_params_t *p = params;
    const nubus_card_ops_t *ops = p && p->kind ? p->kind->ops : NULL;
    if (!card_slot_check_irq(cp, path))
        return false;
    if (ops && ops->checkpoint_check)
        return ops->checkpoint_check(cp, path);
    return !checkpoint_has_error(cp);
}

// Power-on: the card's frames start (a load takes them from the queue).
static void card_power_on(void *self) {
    nubus_card_start_frames(self);
}

static const object_life_t nubus_card_life = {
    .save = card_save, .load = card_load, .power_on = card_power_on, .reset = card_reset, .check = card_check};

// The event types a card registers: its frame (nubus_card_attach_frames).
static const event_decl_t nubus_card_events[] = {
    {.name = "frame", .saved = true},
    {0},
};

static void *card_construct(struct object *self, const void *params, config_t *cfg) {
    const nubus_card_params_t *p = params;
    const nubus_card_kind_t *kind = p->kind;
    nubus_card_obj_t *o = calloc(1, sizeof *o);
    if (!o)
        return NULL;
    nubus_card_t *card = &o->card;
    o->seat = p->seat;
    o->node = self;
    card->object = self;
    card->ops = kind->ops;
    card->cfg = cfg;
    card->kind = kind;
    card->decl = p->decl;
    card->slot = p->decl->slot;
    card->substitute = o->seat.substitute;
    // Say so when the card runs the substitute declaration ROM: it can offer
    // fewer modes and depths than Apple's (S1018-62)
    if (card->substitute)
        out_printf("NuBus slot $%X: %s runs Granny Smith's substitute declaration ROM%s\n", card->slot,
                   kind->display_name ? kind->display_name : kind->id, o->seat.custom_mode[0] ? " (custom mode)" : "");
    // The declaration ROM the card's init reads: on a restore, the one the
    // description carried
    int rc = -1;
    if (!kind->declrom_bus_size || declrom_seat(card, kind, &o->seat, &p->rom))
        rc = card->ops->init(card, cfg, &o->seat);
    if (rc != 0) {
        LOG(0, "Error: slot $%X card '%s' could not be built", card->slot, kind->id ? kind->id : "?");
        free(card->declrom);
        free(card->rom_path);
        free(card->rom_chip);
        free(o);
        return NULL;
    }
    nubus_card_attach_frames(card);
    // The card's views
    card_label(card, o->label, sizeof o->label);
    object_set_label(self, o->label);
    o->fb_node = (display_fb_node_t){.owner = card, .resolve = nubus_fb_resolve, .base = nubus_fb_base};
    o->fb = object_attach_new(self, &display_fb_class, &o->fb_node, "framebuffer", "Framebuffer", 10);
    object_attach_new(self, &nubus_declrom_class, card, "declrom", "Declaration ROM", 20);
    object_attach_new(self, &nubus_clut_class, card, "clut", "CLUT", 30);
    object_attach_new(self, &nubus_mode_class, card, "mode", "Mode", 40);
    // The views its kind declares -- never found by identity tests
    card_views_attach(self, kind->views, card);
    return o;
}

static void card_destroy(void *state, config_t *cfg) {
    nubus_card_obj_t *o = state;
    nubus_card_t *card = &o->card;
    card_slot_delete_views(o->node);
    if (card->ev_frame)
        scheduler_forget_source(cfg->scheduler, card);
    if (card->ops && card->ops->teardown)
        card->ops->teardown(card, cfg);
    free(card->declrom);
    free(card->rom_path);
    free(card->rom_chip);
    free(o);
}

// A card's entry: its seat
static const param_field_t nubus_card_fields[] = {
    PARAM_FIELD(nubus_card_params_t, seat.slot, PARAM_INT, "seat_slot"),
    PARAM_FIELD(nubus_card_params_t, seat.card, PARAM_STR, "seat_card"),
    PARAM_FIELD(nubus_card_params_t, seat.video_mode, PARAM_STR, "seat_video_mode"),
    PARAM_FIELD(nubus_card_params_t, seat.rom, PARAM_STR, "seat_rom"),
    PARAM_FIELD(nubus_card_params_t, seat.monitor, PARAM_STR, "seat_monitor"),
    PARAM_FIELD(nubus_card_params_t, seat.sense, PARAM_UINT, "seat_sense"),
    PARAM_FIELD(nubus_card_params_t, seat.connected, PARAM_BOOL, "seat_connected"),
};
static const object_build_ops_t nubus_card_build = {.fields = nubus_card_fields,
                                                    .n_fields = sizeof nubus_card_fields / sizeof nubus_card_fields[0],
                                                    .construct = card_construct,
                                                    .destroy = card_destroy};

// The class every card's is named after (card_slot_class_named).
static const class_desc_t nubus_card_class = {.name = "nubus_card",
                                              .members = card_members,
                                              .n_members = sizeof(card_members) / sizeof(card_members[0]),
                                              .life = &nubus_card_life,
                                              .build = &nubus_card_build,
                                              .params_size = sizeof(nubus_card_params_t)};

// --- slot node ----------------------------------------------------------------
//
// One per slot that takes a card: its number, whether it is empty, and the
// card child when it is not.

static const member_t slot_members[] = {
    {.kind = MK_ATTR,
     .name = "number",
     .doc = "NuBus slot number ($9..$E)",
     .attr = {.type = VK_INT, .presentation_flags = VFLAG_HEX, .get = card_slot_attr_number}},
    {.kind = MK_ATTR,
     .name = "empty",
     .doc = "True when no card is seated in the slot (it then has no `card` child)",
     .attr = {.type = VK_BOOL, .get = card_slot_attr_empty}                                 },
};

// What the machine-wide questions ask of a slot (card_slots.h).
static display_t *slot_display(card_slot_t *s) {
    nubus_card_t *card = s->card;
    return card->ops && card->ops->display ? card->ops->display(card) : NULL;
}

// The declaration ROM file the card runs (bytes, size, the file it came
// from), for the checkpoint to carry; false for a generated ROM.
static bool slot_rom(const card_slot_t *s, const uint8_t **data, size_t *size, const char **path) {
    const nubus_card_t *card = s->card;
    if (!card->rom_chip || !card->rom_chip_size)
        return false; // a generated ROM the build makes again
    *data = card->rom_chip;
    *size = card->rom_chip_size;
    *path = card->rom_path;
    return true;
}

// The card's hooks the shared slot policies use (card_slots.h).
static void slot_reset(card_slot_t *s) {
    nubus_card_t *card = s->card;
    if (card->ops && card->ops->reset)
        card->ops->reset(card, card->cfg);
}
static bool slot_power_on(card_slot_t *s) {
    nubus_card_t *card = s->card;
    if (!card->ops)
        return true; // no hooks: nothing the power held
    if (!card->ops->power_on)
        return false;
    card->ops->power_on(card, card->cfg);
    return true;
}
static size_t slot_vram(card_slot_t *s, uint8_t **base) {
    nubus_card_t *card = s->card;
    return card->ops && card->ops->vram ? card->ops->vram(card, base) : 0;
}

static const card_slot_ops_t nubus_slot_ops = {
    .display = slot_display,
    .rom = slot_rom,
    .reset = slot_reset,
    .power_on = slot_power_on,
    .vram = slot_vram,
};

// The card the slot's plan seats, as its `card` child.
static void slot_children(const void *params, struct object_emit *e) {
    const nubus_slot_params_t *p = params;
    const nubus_card_kind_t *kind = p->plan.kind;
    if (!kind)
        return;
    nubus_card_params_t card = {.kind = kind, .decl = p->plan.decl, .seat = p->plan.seat, .rom = p->rom};
    object_emit_child(e, "card",
                      card_slot_class_named(&nubus_card_class, kind->class_name ? kind->class_name : kind->id,
                                            "display", nubus_card_events),
                      &card);
}

static void *slot_construct(struct object *self, const void *params, config_t *cfg) {
    const nubus_slot_params_t *p = params;
    const nubus_slot_decl_t *d = p->plan.decl;
    nubus_slot_obj_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->decl = d;
    s->cfg = cfg;
    s->card = machine_built_child(cfg, self, "card");
    s->rec = (card_slot_t){.number = d->slot,
                           .described = true,
                           .seat = p->plan.seat,
                           .card = s->card ? &s->card->card : NULL,
                           .node = self,
                           .fb = s->card ? s->card->fb : NULL,
                           .ops = &nubus_slot_ops};
    // A restore's seat is a file the user supplied: it holds as a boot's
    // entry would, bar the ROM file (the card's comes with the description)
    if (p->definite && !nubus_slot_seat_valid(cfg->machine->nubus_slots, cfg->machine->id, &s->rec.seat)) {
        free(s);
        machine_build_fail("a checkpoint's NuBus slot does not hold");
        return NULL;
    }
    object_set_label(self, d->label ? d->label : "Slot");
    object_set_order(self, d->slot);
    card_slot_register(cfg, &s->rec);
    return s;
}

// A slot's entry: what it seats
static const param_field_t nubus_slot_fields[] = {CARD_SLOT_PARAM_FIELDS(nubus_slot_params_t)};
static const object_build_ops_t nubus_slot_build = {.fields = nubus_slot_fields,
                                                    .n_fields = sizeof nubus_slot_fields / sizeof nubus_slot_fields[0],
                                                    .children = slot_children,
                                                    .construct = slot_construct,
                                                    .destroy = card_slot_destroy};

static const class_desc_t nubus_slot_class = {.name = "nubus_slot",
                                              .role = "nubus_slot",
                                              .doc = "A NuBus slot, and the card in it",
                                              .members = slot_members,
                                              .n_members = sizeof(slot_members) / sizeof(slot_members[0]),
                                              .build = &nubus_slot_build,
                                              .params_size = sizeof(nubus_slot_params_t)};

void nubus_emit_slots(struct object_emit *e, const char *place, const nubus_slot_decl_t *slots,
                      const machine_slots_t *o) {
    nubus_slot_plan_t plan[NUBUS_OBJ_SLOTS];
    int n = nubus_plan_slots(slots, o, plan, NUBUS_OBJ_SLOTS);
    for (int i = 0; i < n; i++) {
        int slot = plan[i].decl->slot;
        nubus_slot_params_t sp = {.plan = plan[i], .rom = o->slot_rom[slot], .definite = o->slots_definite};
        object_emit_entry_at(e, place, "slot", slot, &nubus_slot_class, NULL, 0, &sp);
    }
}

// --- the nubus node -------------------------------------------------------------
//
// `machine.nubus`, where the board's glue decodes slot space: its slots are
// its entries, and it claims their space (nubus_decode_claim).

static void nubus_children(const void *params, struct object_emit *e) {
    const nubus_params_t *p = params;
    nubus_emit_slots(e, NULL, p->slots, p->opts);
}

static void *nubus_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    object_set_label(self, "NuBus");
    object_set_order(self, OBJ_ORDER_NUBUS);
    return nubus_decode_claim(cfg);
}

static void nubus_destroy(void *state, config_t *cfg) {
    (void)cfg;
    nubus_decode_free(state);
}

static const object_build_ops_t nubus_build = {
    .children = nubus_children, .construct = nubus_construct, .destroy = nubus_destroy};

const class_desc_t nubus_class = {
    .name = "nubus",
    .doc = "The NuBus expansion bus: slots and their cards",
    .build = &nubus_build,
    .params_size = sizeof(nubus_params_t),
};
