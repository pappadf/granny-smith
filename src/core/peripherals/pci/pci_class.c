// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pci_class.c
// The PCI slots and cards as objects of the machine (docs/internals/core/
// peripherals/pci.md, "Object model").
//
// A slot is `<bridge>.slot[N]` (class pci_slot), an entry of the host bridge
// that decodes it, which the family's children() declares (pci_emit_slots)
// for every slot the machine declares.  A soldered function the machine
// declares as one (pci_slot_decl_t.function) has no slot: it is the card
// object itself, under the bridge by its role's name (`scsi[n]`), and keeps
// its slot record for the machine-wide questions.  It describes the board: its
// declaration (number, label, bus, device, irq) and whether it is `empty`.
// The card in it is its `card` child, an object of the card's own class (the
// kind's class_name, or its id), which the slot's children() declares; its
// construct builds the device, its `config` child exposes the live header
// (command/status and the six BARs plus the expansion-ROM BAR), a display
// card has the shared `framebuffer` node, and a kind's own views are those it
// declares (views), never found by identity tests here.  The card's chip state
// is the card's: its events are named by the card's path.  A card object's
// block is its header and its state; its reset is PCI RST#.

#include "card_registry.h"
#include "card_slots.h"
#include "card_view.h"
#include "check_facts.h"
#include "config_space.h"
#include "description.h"
#include "display.h"
#include "display_class.h"
#include "log.h"
#include "machine_profile.h"
#include "object.h"
#include "pci.h"
#include "scsi.h"
#include "system_internal.h"
#include "value.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(pci_slot, .role = "pci_slot");

#define PCI_OBJ_SLOTS 16 // slot numbers are 1-based

// A card object's state: the device and the views attached under its node.
typedef struct pci_card_obj {
    pci_device_t *dev;
    const pci_card_kind_t *kind; // as the slot seats it (a variant, say)
    struct object *node;
    struct object *config;
    object_cache_t bars; // the bar nodes, by BAR index; their data is this record
    struct object *fb; // the device's framebuffer node, when it has a display
    display_fb_node_t fb_node; // instance data for the shared framebuffer class
    config_t *cfg;
} pci_card_obj_t;

// A slot object's state: its record (card_slots.h) and its declaration.
typedef struct pci_slot_obj {
    card_slot_t rec;
    const pci_slot_decl_t *decl;
    pci_card_obj_t *card;
    config_t *cfg;
} pci_slot_obj_t;
// card_slot_destroy frees the state through its record
_Static_assert(offsetof(pci_slot_obj_t, rec) == 0, "a slot's record leads its state");

// What a slot is built from: its plan (pci_plan_slots), and on a restore the
// ROM its card ran, as the description carried it.
typedef struct pci_slot_params {
    pci_slot_plan_t plan;
    rom_image_t rom;
    bool definite;
} pci_slot_params_t;

// What a card is built from.
typedef struct pci_card_params {
    const pci_card_kind_t *kind;
    const pci_slot_decl_t *decl;
    slot_opts_t seat;
    rom_image_t rom;
} pci_card_params_t;

// === catalog.pci_cards ======================================================

// Every registered PCI card-driver id, as VK_LIST<VK_STRING> (catalog.pci_cards).
value_t pci_cards_list(void) {
    return card_registry_list((const void *const *)pci_card_registry(), "catalog.pci_cards");
}

// === BAR nodes ==============================================================

// The slot record a config/bar node belongs to (both carry it as their
// instance data, so their accessors reach the live device and BAR index).
static pci_card_obj_t *node_rec(struct object *self) {
    return (pci_card_obj_t *)object_data(self);
}

// The BAR index a bar node stands for (its cache index), and the slot record
// it belongs to (its instance data).
static int bar_index_of(struct object *self, pci_card_obj_t **rec_out) {
    if (rec_out)
        *rec_out = node_rec(self);
    return object_entry_index(self);
}

static DEF_GETTER(bar_attr_index) {
    return val_int(bar_index_of(self, NULL));
}

static DEF_GETTER(bar_attr_base) {
    pci_card_obj_t *rec = NULL;
    int b = bar_index_of(self, &rec);
    return val_uint(4, (rec && rec->dev && b >= 0) ? pci_cfg_bar_base(rec->dev, b) : 0);
}

static DEF_GETTER(bar_attr_size) {
    pci_card_obj_t *rec = NULL;
    int b = bar_index_of(self, &rec);
    return val_uint(4, (rec && rec->dev && b >= 0) ? pci_cfg_bar_size(rec->dev, b) : 0);
}

static DEF_GETTER(bar_attr_mapped) {
    pci_card_obj_t *rec = NULL;
    int b = bar_index_of(self, &rec);
    return val_bool(rec && rec->dev && b >= 0 && pci_cfg_bar_enabled(rec->dev, b));
}

static DEF_GETTER(bar_attr_kind) {
    pci_card_obj_t *rec = NULL;
    int b = bar_index_of(self, &rec);
    if (!rec || !rec->dev || b < 0 || !rec->dev->decl)
        return val_str("");
    if (b == PCI_ROM_BAR_INDEX)
        return val_str("rom");
    switch (rec->dev->decl->bar[b].kind) {
    case PCI_BAR_MEM:
        return val_str("mem");
    case PCI_BAR_MEM_PREFETCH:
        return val_str("mem_prefetch");
    case PCI_BAR_IO:
        return val_str("io");
    case PCI_BAR_NONE:
    default:
        return val_str("");
    }
}

static const member_t bar_members[] = {
    {.kind = MK_ATTR,
     .name = "index",
     .doc = "BAR number (6 = the expansion-ROM BAR at config $30)",
     .attr = {.type = VK_INT, .get = bar_attr_index}                                 },
    {.kind = MK_ATTR,
     .name = "base",
     .doc = "Decoded base address assigned by the guest's firmware",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = bar_attr_base}},
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "Region size in bytes (what the $FFFFFFFF sizing probe reports)",
     .attr = {.type = VK_UINT, .get = bar_attr_size}                                 },
    {.kind = MK_ATTR,
     .name = "kind",
     .doc = "Space this BAR decodes: mem / mem_prefetch / io / rom",
     .attr = {.type = VK_STRING, .get = bar_attr_kind}                               },
    {.kind = MK_ATTR,
     .name = "mapped",
     .doc = "True while the device actually decodes this region",
     .attr = {.type = VK_BOOL, .get = bar_attr_mapped}                               },
};
static const class_desc_t pci_bar_class = {
    .name = "pci_bar", .members = bar_members, .n_members = sizeof(bar_members) / sizeof(bar_members[0])};

// === config node ============================================================

static DEF_GETTER(cfg_attr_command) {
    pci_card_obj_t *n = node_rec(self);
    return val_uint(2, (n && n->dev) ? n->dev->cfg.command : 0);
}
static DEF_GETTER(cfg_attr_status) {
    pci_card_obj_t *n = node_rec(self);
    return val_uint(2, (n && n->dev) ? n->dev->cfg.status : 0);
}
static DEF_GETTER(cfg_attr_cache_line) {
    pci_card_obj_t *n = node_rec(self);
    return val_uint(1, (n && n->dev) ? n->dev->cfg.cache_line_size : 0);
}
static DEF_GETTER(cfg_attr_int_line) {
    pci_card_obj_t *n = node_rec(self);
    return val_int((n && n->dev) ? n->dev->cfg.interrupt_line : 0);
}
static DEF_GETTER(cfg_attr_rom_bar) {
    pci_card_obj_t *n = node_rec(self);
    return val_uint(4, (n && n->dev) ? n->dev->cfg.rom_bar : 0);
}
static DEF_GETTER(cfg_attr_rom_size) {
    pci_card_obj_t *n = node_rec(self);
    return val_uint(4, (n && n->dev) ? (uint64_t)n->dev->rom_size : 0);
}

// A bar node exists for every BAR the device declares, plus the ROM BAR
// when it carries one; enumeration keys off node existence.
static struct object *pci_bar_get(struct object *self, int index) {
    pci_card_obj_t *n = node_rec(self);
    if (!n || index < 0 || index >= PCI_BAR_SLOTS)
        return NULL;
    return object_cache_find(&n->bars, index);
}

static const member_t config_members[] = {
    {.kind = MK_ATTR,
     .name = "command",
     .doc = "Config $04 command register (bit 0 = I/O, 1 = memory, 2 = bus master)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = cfg_attr_command}},
    {.kind = MK_ATTR,
     .name = "status",
     .doc = "Config $06 status register",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = cfg_attr_status} },
    {.kind = MK_ATTR,
     .name = "cache_line",
     .doc = "Config $0C cache line size, in longwords",
     .attr = {.type = VK_UINT, .get = cfg_attr_cache_line}                              },
    {.kind = MK_ATTR,
     .name = "interrupt_line",
     .doc = "Config $3C interrupt line — the controller line number the OS stored",
     .attr = {.type = VK_INT, .get = cfg_attr_int_line}                                 },
    {.kind = MK_ATTR,
     .name = "rom_bar",
     .doc = "Config $30 expansion-ROM BAR (bit 0 = decode enable)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = cfg_attr_rom_bar}},
    {.kind = MK_ATTR,
     .name = "rom_size",
     .doc = "Expansion-ROM image size in bytes (0 = no ROM)",
     .attr = {.type = VK_UINT, .get = cfg_attr_rom_size}                                },
};
// `config.bar` -- the BAR collection: a container whose entries are the bar
// nodes.  Its instance data is the slot record, like the config node's.
static const collection_desc_t pci_bars = {
    .entry = &pci_bar_class,
    .by_index = {.get = pci_bar_get, .slots = PCI_BAR_SLOTS},
    .name = "pci_bars",
    .entries_doc = "Base address registers; index 0..5, plus 6 for the expansion ROM",
};

static const class_desc_t pci_config_class = {
    .name = "pci_config", .members = config_members, .n_members = sizeof(config_members) / sizeof(config_members[0])};

// === card node ==============================================================

static pci_card_obj_t *card_obj(struct object *self) {
    return (pci_card_obj_t *)object_data(self);
}
static pci_device_t *card_dev(struct object *self) {
    pci_card_obj_t *c = card_obj(self);
    return c ? c->dev : NULL;
}

static DEF_GETTER(card_attr_name) {
    pci_device_t *d = card_dev(self);
    return val_str((d && d->ops && d->ops->name) ? d->ops->name(d) : "");
}
static DEF_GETTER(card_attr_id) {
    pci_card_obj_t *c = card_obj(self);
    return val_str(c && c->kind && c->kind->id ? c->kind->id : "");
}
static DEF_GETTER(card_attr_vendor) {
    pci_device_t *d = card_dev(self);
    return val_uint(2, (d && d->decl) ? d->decl->vendor_id : 0);
}
static DEF_GETTER(card_attr_device) {
    pci_device_t *d = card_dev(self);
    return val_uint(2, (d && d->decl) ? d->decl->device_id : 0);
}
static DEF_GETTER(card_attr_class) {
    pci_device_t *d = card_dev(self);
    return val_uint(4, (d && d->decl) ? d->decl->class_code : 0);
}

static const member_t card_members[] = {
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Card kind id (catalog.pci_cards)",
     .attr = {.type = VK_STRING, .get = card_attr_id}                                                                 },
    {.kind = MK_ATTR, .name = "name", .doc = "Device display name", .attr = {.type = VK_STRING, .get = card_attr_name}},
    {.kind = MK_ATTR,
     .name = "vendor_id",
     .doc = "PCI vendor id (config $00)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = card_attr_vendor}                              },
    {.kind = MK_ATTR,
     .name = "device_id",
     .doc = "PCI device id (config $02)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = card_attr_device}                              },
    {.kind = MK_ATTR,
     .name = "class_code",
     .doc = "24-bit class / subclass / prog-if (config $09..$0B)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = card_attr_class}                               },
};

// The card's block: its header, its slot's interrupt request
// (card_slot_save_irq), then its own state -- which a device's check reads to
// the end of the block.
static void card_save(void *self, checkpoint_t *cp) {
    pci_device_t *dev = ((pci_card_obj_t *)self)->dev;
    system_write_checkpoint_data(cp, &dev->cfg, sizeof(dev->cfg), "pci.cfg");
    card_slot_save_irq(((pci_card_obj_t *)self)->cfg, dev->slot_index, cp);
    uint64_t frame[2] = {dev->vbl_at, dev->vbl_period}; // the raster's frame (pci_card_frame_pos)
    system_write_checkpoint_data(cp, frame, sizeof frame, "pci.frame");
    if (dev->ops && dev->ops->checkpoint_save)
        dev->ops->checkpoint_save(dev, cp);
}

// Loaded over the card as built.  Its decode is a function of the header,
// so the header read is all a restore of it takes.
static void card_load(void *self, checkpoint_t *cp) {
    pci_device_t *dev = ((pci_card_obj_t *)self)->dev;
    system_read_checkpoint_data(cp, &dev->cfg, sizeof(dev->cfg), "pci.cfg");
    pci_device_regions_changed(dev);
    card_slot_load_irq(((pci_card_obj_t *)self)->cfg, dev->slot_index, cp);
    uint64_t frame[2];
    system_read_checkpoint_data(cp, frame, sizeof frame, "pci.frame");
    dev->vbl_at = frame[0];
    dev->vbl_period = frame[1];
    if (dev->ops && dev->ops->checkpoint_restore)
        dev->ops->checkpoint_restore(dev, cp);
}

// PCI RST#: the header returns to power-on (command clear: nothing decodes),
// then the card's own reset.  The slot table's interrupt line goes back into
// $3C last, as on the cold path (pci_bus_seat_cards), so a card's own reset
// value does not survive it and a restart reads what a cold boot reads.
static void card_reset(void *self) {
    pci_card_obj_t *c = self;
    pci_cfg_reset(c->dev);
    pci_device_regions_changed(c->dev);
    if (c->dev->ops && c->dev->ops->reset)
        c->dev->ops->reset(c->dev, c->cfg);
    if (c->dev->interrupt_line_seed)
        c->dev->cfg.interrupt_line = c->dev->interrupt_line_seed;
}

// Pure: a card's block, of a card of `kind`: its header record, then what
// its device's own check reads.
static bool kind_check(const pci_card_kind_t *kind, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    uint64_t size = 0;
    if (!checkpoint_peek_record_size(cp, &size) || size != sizeof(pci_cfg_state_t))
        return false;
    pci_cfg_state_t hdr;
    system_read_checkpoint_data(cp, &hdr, sizeof hdr, "pci.cfg");
    if (!card_slot_check_irq(cp, path))
        return false;
    uint64_t size_frame = 0;
    if (!checkpoint_peek_record_size(cp, &size_frame) || size_frame != 2 * sizeof(uint64_t))
        return false;
    uint64_t frame[2];
    system_read_checkpoint_data(cp, frame, sizeof frame, "pci.frame");
    const pci_card_kind_t *base = kind ? pci_card_base(kind) : NULL;
    const pci_device_ops_t *ops = base ? base->ops : NULL;
    if (ops && ops->checkpoint_check)
        return ops->checkpoint_check(cp, path, facts);
    return !checkpoint_has_error(cp);
}

static bool card_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    const pci_card_params_t *p = params;
    return kind_check(p ? p->kind : NULL, cp, path, facts);
}

// The invariants across blocks the cards take part in: every registered
// kind's own (pci_card_kind_t.invariants), each list run once however many
// kinds share it.
static bool kinds_invariants_hold(const check_facts_t *facts, char *why, size_t why_size) {
    const check_invariant_t *seen[16];
    size_t n_seen = 0;
    for (const pci_card_kind_t *const *k = pci_card_registry(); *k; k++) {
        const check_invariant_t *list = (*k)->invariants;
        bool dup = false;
        for (size_t i = 0; i < n_seen && !dup; i++)
            dup = seen[i] == list;
        if (!list || dup)
            continue;
        if (n_seen < sizeof seen / sizeof seen[0])
            seen[n_seen++] = list;
        for (const check_invariant_t *inv = list; inv->holds; inv++)
            if (!inv->holds(facts, why, why_size))
                return false;
    }
    return true;
}
static const check_invariant_t pci_card_invariants[] = {
    {.name = "the card kinds' invariants", .holds = kinds_invariants_hold},
    {0},
};

static const object_life_t pci_card_life = {
    .save = card_save, .load = card_load, .reset = card_reset, .check = card_check, .invariants = pci_card_invariants};

// The role a card kind's node carries, from its UI group: a display, a SCSI
// controller, an Ethernet controller, or none.
static const char *pci_card_role(const pci_card_kind_t *k) {
    const char *group = k ? k->card_class : NULL;
    if (!group)
        return pci_card_monitors(k) ? "display" : NULL;
    if (strcmp(group, "display") == 0)
        return "display";
    if (strcmp(group, "scsi") == 0)
        return "scsi_controller";
    if (strcmp(group, "network") == 0)
        return "ethernet";
    return NULL;
}

// The framebuffer node: display_class.c's, shared with NuBus and the built-in
// chips.  It reaches the device's live descriptor through its `display` op
// and its base through the optional `fb_base` op.
static display_t *pci_fb_resolve(void *owner) {
    pci_device_t *dev = (pci_device_t *)owner;
    return (dev && dev->ops && dev->ops->display) ? dev->ops->display(dev) : NULL;
}
static uint64_t pci_fb_base(void *owner) {
    pci_device_t *dev = (pci_device_t *)owner;
    return (dev && dev->ops && dev->ops->fb_base) ? dev->ops->fb_base(dev) : 0;
}

// The card's views: its live header, its framebuffer, and its kind's own.
static void card_attach_views(pci_card_obj_t *c) {
    pci_device_t *dev = c->dev;
    // The live config header, Advanced so it doesn't clutter the default
    // SYSTEM tree.  Its instance data is the card: the BAR children reach the
    // device through it.
    c->config = object_attach_new(c->node, &pci_config_class, c, "config", "Config space", 10);
    if (c->config) {
        object_set_category(c->config, M_CAT_ADVANCED);
        struct object *bars = object_collection_new(&pci_bars, c, "bar");
        if (bars) {
            object_set_label(bars, "BARs");
            object_set_order(bars, 10);
            object_attach(c->config, bars);
        }
        c->bars = (object_cache_t)OBJECT_CACHE(&pci_bar_class, "bar");
        object_cache_set_parent(&c->bars, bars);
        for (int b = 0; b < PCI_BAR_SLOTS; b++) {
            if (!pci_cfg_bar_size(dev, b))
                continue;
            struct object *bar = object_cache_at(&c->bars, b, c);
            if (!bar)
                continue;
            object_set_label(bar, "BAR");
            object_set_order(bar, b);
        }
    }
    // Every device that produces a display gets the shared framebuffer node
    // -- the one `machine.screen.source` resolves to while it is the primary
    // display.
    if (dev->ops && dev->ops->display) {
        c->fb_node = (display_fb_node_t){.owner = dev, .resolve = pci_fb_resolve, .base = pci_fb_base};
        c->fb = object_attach_new(c->node, &display_fb_class, &c->fb_node, "framebuffer", "Framebuffer", 10);
    }
    // The views its kind declares -- never found by identity tests
    if (c->kind)
        card_views_attach(c->node, c->kind->views, dev->priv);
}

static void *card_construct(struct object *self, const void *params, config_t *cfg) {
    const pci_card_params_t *p = params;
    pci_card_obj_t *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->kind = p->kind;
    c->node = self;
    c->cfg = cfg;
    // A card that runs its own FCode gets it before it is built: the image the
    // description carries on a restore, else the slot's file or the offers
    // (the slot's plan found one).
    rom_image_t prom = {0};
    if (p->kind->requires_prom && !pci_card_rom_copy(&p->rom, &prom)) {
        LOG(0, "slot %d: no expansion ROM available for the %s", p->decl->slot,
            p->kind->display_name ? p->kind->display_name : p->kind->id);
        free(c);
        return NULL;
    }
    // A variant is built by the card it is a variant of.
    c->dev =
        pci_card_construct(pci_card_base(p->kind), NULL, p->decl->slot, cfg, (uint8_t *)prom.data, prom.size, &p->seat);
    if (!c->dev) {
        LOG(0, "slot %d: card '%s' could not be built", p->decl->slot, p->kind->id);
        free(c);
        return NULL;
    }
    c->dev->kind = p->kind;
    c->dev->object = self;
    // A declared ROM BAR the device backs with nothing: the default face
    if (c->dev->decl && c->dev->decl->rom_size && c->dev->backing[PCI_ROM_BAR_INDEX].kind == PCI_BACKING_NONE)
        pci_bar_backing_iface(c->dev, PCI_ROM_BAR_INDEX, &pci_rom_bar_iface, c->dev);
    object_set_label(self, (c->dev->ops && c->dev->ops->name) ? c->dev->ops->name(c->dev) : "Card");
    // The chip's events are the card's, by the card's path: the chip is not
    // the data of any node
    if (c->dev->priv)
        scheduler_set_source_object(cfg->scheduler, c->dev->priv, self);
    card_attach_views(c);
    return c;
}

static void card_destroy(void *state, config_t *cfg) {
    pci_card_obj_t *c = state;
    // The bar nodes are not attached to the config node (the collection
    // serves them), so they go first; then the other views
    object_cache_clear(&c->bars);
    card_slot_delete_views(c->node);
    if (c->dev && c->dev->bus)
        pci_bus_remove_device(c->dev->bus, c->dev);
    pci_device_free(c->dev, cfg);
    free(c);
}

// A SCSI controller's bus is its child, `<card>.bus` (pci_card_kind_t.brings_scsi_bus).
static void card_emit_bus(const pci_card_kind_t *kind, struct object_emit *e) {
    if (kind && kind->brings_scsi_bus)
        object_emit_with(e, "bus", &scsi_bus_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                         &(machine_scsi_params_t){.own_node = true});
}

static void card_children(const void *params, struct object_emit *e) {
    card_emit_bus(((const pci_card_params_t *)params)->kind, e);
}

// The card's device and its child bus are joined (a SCSI controller's).
static void card_connect(struct object *self, config_t *cfg) {
    pci_card_obj_t *c = object_data(self);
    if (!c || !c->kind || !c->kind->connect_scsi_bus)
        return;
    struct scsi *bus = machine_built_child(cfg, self, "bus");
    if (bus)
        c->kind->connect_scsi_bus(c->dev, bus, cfg);
}

// A card's entry: its seat
static const param_field_t pci_card_fields[] = {
    PARAM_FIELD(pci_card_params_t, seat.slot, PARAM_INT, "seat_slot"),
    PARAM_FIELD(pci_card_params_t, seat.card, PARAM_STR, "seat_card"),
    PARAM_FIELD(pci_card_params_t, seat.video_mode, PARAM_STR, "seat_video_mode"),
    PARAM_FIELD(pci_card_params_t, seat.rom, PARAM_STR, "seat_rom"),
    PARAM_FIELD(pci_card_params_t, seat.monitor, PARAM_STR, "seat_monitor"),
    PARAM_FIELD(pci_card_params_t, seat.sense, PARAM_UINT, "seat_sense"),
    PARAM_FIELD(pci_card_params_t, seat.connected, PARAM_BOOL, "seat_connected"),
};
static const object_build_ops_t pci_card_build = {.fields = pci_card_fields,
                                                  .n_fields = sizeof pci_card_fields / sizeof pci_card_fields[0],
                                                  .children = card_children,
                                                  .construct = card_construct,
                                                  .connect = card_connect,
                                                  .destroy = card_destroy};

// The class every card's is named after (card_slot_class_named).
static const class_desc_t pci_card_class = {
    .name = "pci_card",
    .doc = "A PCI device: its configuration header, BARs and the function behind them",
    .members = card_members,
    .n_members = sizeof(card_members) / sizeof(card_members[0]),
    .life = &pci_card_life,
    .build = &pci_card_build,
    .params_size = sizeof(pci_card_params_t)};

// === slot node ==============================================================

static const pci_slot_decl_t *node_slot_decl(struct object *self) {
    const pci_slot_obj_t *s = (const pci_slot_obj_t *)object_data(self);
    return s ? s->decl : NULL;
}
static DEF_GETTER(slot_attr_label) {
    const pci_slot_decl_t *d = node_slot_decl(self);
    return val_str((d && d->label) ? d->label : "");
}
static DEF_GETTER(slot_attr_firmware_name) {
    const pci_slot_decl_t *d = node_slot_decl(self);
    return val_str((d && d->detail) ? d->detail : "");
}
static DEF_GETTER(slot_attr_bus) {
    const pci_slot_decl_t *d = node_slot_decl(self);
    return val_int(d ? d->bus : -1);
}
static DEF_GETTER(slot_attr_device) {
    const pci_slot_decl_t *d = node_slot_decl(self);
    return val_int(d ? d->device : -1);
}
static DEF_GETTER(slot_attr_irq) {
    const pci_slot_decl_t *d = node_slot_decl(self);
    return val_int(d ? d->int_line : -1);
}

static const member_t slot_members[] = {
    {.kind = MK_ATTR,
     .name = "number",
     .doc = "Logical slot number (1-based, in the machine's declared order)",
     .attr = {.type = VK_INT, .get = card_slot_attr_number}     },
    {.kind = MK_ATTR,
     .name = "empty",
     .doc = "True when no card is seated in the slot (it then has no `card` child)",
     .attr = {.type = VK_BOOL, .get = card_slot_attr_empty}     },
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The slot's name, as Apple's documentation gives it (\"PCI slot A1\")",
     .attr = {.type = VK_STRING, .get = slot_attr_label}        },
    {.kind = MK_ATTR,
     .name = "firmware_name",
     .doc = "The firmware's own name for the slot (\"A1\", \"SLOT1_PCI0\", \"VCI\")",
     .attr = {.type = VK_STRING, .get = slot_attr_firmware_name}},
    {.kind = MK_ATTR,
     .name = "bus",
     .doc = "Host-bridge bus index this slot sits on",
     .attr = {.type = VK_INT, .get = slot_attr_bus}             },
    {.kind = MK_ATTR,
     .name = "device",
     .doc = "PCI device number (IDSEL AD line) on that bus",
     .attr = {.type = VK_INT, .get = slot_attr_device}          },
    {.kind = MK_ATTR,
     .name = "irq",
     .doc = "Interrupt-controller line the slot's strapped INTA-D reaches",
     .attr = {.type = VK_INT, .get = slot_attr_irq}             },
};

// What the machine-wide questions ask of a slot (card_slots.h).
static display_t *slot_display(card_slot_t *s) {
    pci_device_t *dev = s->card;
    return dev->ops && dev->ops->display ? dev->ops->display(dev) : NULL;
}

// A pass-through card (pci_card_kind_t.passes_through_monitor) answers
// display() only while it holds the output: then the monitor shows it,
// whichever device it is connected to.
static bool slot_holds_monitor(card_slot_t *s) {
    pci_device_t *dev = s->card;
    const pci_card_kind_t *k = dev->kind;
    return k && k->passes_through_monitor && slot_display(s);
}

static bool slot_rom(const card_slot_t *s, const uint8_t **data, size_t *size, const char **path) {
    const pci_device_t *dev = s->card;
    if (!dev->rom || !dev->rom_size)
        return false;
    *data = dev->rom;
    *size = dev->rom_size;
    *path = NULL;
    return true;
}

// The device's hooks the shared slot policies use (card_slots.h).
static void slot_reset(card_slot_t *s) {
    pci_device_t *dev = s->card;
    if (dev->ops && dev->ops->reset)
        dev->ops->reset(dev, ((pci_slot_obj_t *)s)->cfg);
}
static bool slot_power_on(card_slot_t *s) {
    pci_device_t *dev = s->card;
    if (!dev->ops)
        return true; // no hooks: nothing the power held
    if (!dev->ops->power_on)
        return false;
    dev->ops->power_on(dev, ((pci_slot_obj_t *)s)->cfg);
    return true;
}
static size_t slot_vram(card_slot_t *s, uint8_t **base) {
    pci_device_t *dev = s->card;
    return dev->ops && dev->ops->vram ? dev->ops->vram(dev, base) : 0;
}

static const card_slot_ops_t pci_slot_ops = {
    .display = slot_display,
    .holds_monitor = slot_holds_monitor,
    .rom = slot_rom,
    .reset = slot_reset,
    .power_on = slot_power_on,
    .vram = slot_vram,
};

// The class of a card node of `kind`: named by its class name (else its id),
// with its role and the event types its device registers (its own, else its
// base card's).
static const class_desc_t *pci_card_class_of(const pci_card_kind_t *kind) {
    const char *name = kind->class_name ? kind->class_name : kind->id;
    const pci_card_kind_t *base = pci_card_base(kind);
    const event_decl_t *events = kind->events ? kind->events : base ? base->events : NULL;
    return card_slot_class_named(&pci_card_class, name, pci_card_role(kind), events);
}

// The card the slot's plan seats, as its `card` child.
static void slot_children(const void *params, struct object_emit *e) {
    const pci_slot_params_t *p = params;
    const pci_slot_plan_t *plan = &p->plan;
    if (!plan->kind)
        return;
    pci_card_params_t card = {.kind = plan->kind, .decl = plan->decl, .seat = plan->seat, .rom = p->rom};
    object_emit_child(e, "card", pci_card_class_of(plan->kind), &card);
}

static void *slot_construct(struct object *self, const void *params, config_t *cfg) {
    const pci_slot_params_t *p = params;
    const pci_slot_decl_t *d = p->plan.decl;
    pci_slot_obj_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->decl = d;
    s->cfg = cfg;
    s->card = machine_built_child(cfg, self, "card");
    s->rec = (card_slot_t){.number = d->slot,
                           .bus = d->bus,
                           .described = p->plan.entry.slot == d->slot,
                           .seat = p->plan.entry,
                           .card = s->card ? s->card->dev : NULL,
                           .node = self,
                           .fb = s->card ? s->card->fb : NULL,
                           .ops = &pci_slot_ops};
    // A restore's seat is a file the user supplied: it holds as a boot's
    // entry would, bar the PROM file (the card's comes with the description)
    if (p->definite && s->rec.described &&
        !pci_slot_seat_valid(cfg->machine->pci_slots, cfg->machine->id, &s->rec.seat)) {
        free(s);
        machine_build_fail("a checkpoint's PCI slot does not hold");
        return NULL;
    }
    object_set_label(self, d->label ? d->label : "Slot");
    object_set_order(self, d->slot);
    card_slot_register(cfg, &s->rec);
    return s;
}

// A slot's entry: what it seats
static const param_field_t pci_slot_fields[] = {CARD_SLOT_PARAM_FIELDS(pci_slot_params_t)};
static const object_build_ops_t pci_slot_build = {.fields = pci_slot_fields,
                                                  .n_fields = sizeof pci_slot_fields / sizeof pci_slot_fields[0],
                                                  .children = slot_children,
                                                  .construct = slot_construct,
                                                  .destroy = card_slot_destroy};

// --- soldered function -------------------------------------------------------
//
// A function soldered to the board (pci_slot_decl_t.function): the card
// object at `<bridge>.<function>[n]`, built from its slot's plan, with the
// slot's record but no slot node.  Its node's data is the card's, so its
// members and its block are a card's.

static void function_destroy(void *state, config_t *cfg);

static void *function_construct(struct object *self, const void *params, config_t *cfg) {
    const pci_slot_params_t *p = params;
    const pci_slot_plan_t *plan = &p->plan;
    if (!plan->kind)
        return NULL;
    pci_card_params_t card = {.kind = plan->kind, .decl = plan->decl, .seat = plan->seat, .rom = p->rom};
    pci_card_obj_t *c = card_construct(self, &card, cfg);
    if (!c)
        return NULL;
    pci_slot_obj_t *s = calloc(1, sizeof *s);
    if (!s) {
        card_destroy(c, cfg);
        return NULL;
    }
    s->decl = plan->decl;
    s->cfg = cfg;
    s->card = c;
    s->rec = (card_slot_t){.number = plan->decl->slot,
                           .bus = plan->decl->bus,
                           .described = plan->entry.slot == plan->decl->slot,
                           .seat = plan->entry,
                           .card = c->dev,
                           .node = self,
                           .fb = c->fb,
                           .ops = &pci_slot_ops};
    // A restore's seat holds as a boot's entry would (slot_construct)
    if (p->definite && s->rec.described &&
        !pci_slot_seat_valid(cfg->machine->pci_slots, cfg->machine->id, &s->rec.seat)) {
        function_destroy(s, cfg);
        machine_build_fail("a checkpoint's PCI function does not hold");
        return NULL;
    }
    object_set_data(self, c); // the node is the card's
    object_set_order(self, plan->decl->slot);
    card_slot_register(cfg, &s->rec);
    return s;
}

static void function_destroy(void *state, config_t *cfg) {
    pci_slot_obj_t *s = state;
    card_slot_unregister(cfg, &s->rec); // a no-op before it is registered
    card_destroy(s->card, cfg);
    free(s);
}

static void function_children(const void *params, struct object_emit *e) {
    card_emit_bus(((const pci_slot_params_t *)params)->plan.kind, e);
}

// A soldered function's block is its card's, read and written by the card's
// life; its parameters are its slot's plan, so its check reads the kind there.
static void function_save(void *self, checkpoint_t *cp) {
    card_save(((pci_slot_obj_t *)self)->card, cp);
}
static void function_load(void *self, checkpoint_t *cp) {
    card_load(((pci_slot_obj_t *)self)->card, cp);
}
static void function_reset(void *self) {
    card_reset(((pci_slot_obj_t *)self)->card);
}
static bool function_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    const pci_slot_params_t *p = params;
    return kind_check(p ? p->plan.kind : NULL, cp, path, facts);
}
static const object_life_t pci_function_life = {.save = function_save,
                                                .load = function_load,
                                                .reset = function_reset,
                                                .check = function_check,
                                                .invariants = pci_card_invariants};

static const object_build_ops_t pci_function_build = {.children = function_children,
                                                      .construct = function_construct,
                                                      .connect = card_connect,
                                                      .destroy = function_destroy,
                                                      .life = &pci_function_life};

static const class_desc_t pci_slot_class = {.name = "pci_slot",
                                            .role = "pci_slot",
                                            .doc = "A PCI slot: its declaration, and the card in it",
                                            .members = slot_members,
                                            .n_members = sizeof(slot_members) / sizeof(slot_members[0]),
                                            .build = &pci_slot_build,
                                            .params_size = sizeof(pci_slot_params_t)};

void pci_emit_slots(struct object_emit *e, const char *place, int bus_index, const pci_slot_decl_t *slots,
                    const machine_slots_t *o) {
    pci_slot_plan_t plan[PCI_OBJ_SLOTS];
    int n = pci_plan_slots(slots, o, plan, PCI_OBJ_SLOTS);
    for (int i = 0; i < n; i++) {
        const pci_slot_decl_t *d = plan[i].decl;
        if (d->bus != bus_index)
            continue;
        pci_slot_params_t sp = {.plan = plan[i], .rom = o->slot_rom[d->slot], .definite = o->slots_definite};
        if (d->function && d->kind != PCI_SLOT_SOCKET) {
            // A soldered function: the card itself, by its role's name
            if (!plan[i].kind)
                continue;
            const class_desc_t *cls = pci_card_class_of(plan[i].kind);
            if (d->function_index < 0)
                object_emit_with_at(e, place, d->function, cls, &pci_function_build, sizeof sp, &sp);
            else
                object_emit_entry_at(e, place, d->function, d->function_index, cls, &pci_function_build, sizeof sp,
                                     &sp);
            continue;
        }
        object_emit_entry_at(e, place, "slot", d->slot, &pci_slot_class, NULL, 0, &sp);
    }
}
