// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_config.c
// The machine-description tree (catalog.profile), the default configuration
// (catalog.default_config) and the boot document's resolution into
// construction arguments.  See machine_config.h.
//
// One rule runs through all of it: the core owns every hardware fact and
// every user-visible string about hardware.  The tree says what can be
// configured and what each thing is called; the document says what this
// machine has; a frontend renders the one and edits the other without
// knowing any machine, bus or card.

#include "machine_config.h"

#include "card_registry.h"
#include "drive_catalog.h"
#include "machine_profile.h"
#include "monitor_catalog.h"
#include "nubus.h"
#include "prom.h"
#include "rtc.h"
#include "scsi.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "vrom.h"
#include "nubus/card.h"
#include "pci/pci.h"
#include "pci/pci_card.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// One scalar machine option the document chose, by option id (memory travels
// as ram_kb): the description's root `options` map, once resolved.
#define MACHINE_OPTIONS_MAX   8
#define MACHINE_OPTION_ID_MAX 24
typedef struct machine_option_value {
    char id[MACHINE_OPTION_ID_MAX];
    char value[MACHINE_OPTION_ID_MAX];
} machine_option_value_t;

// ============================================================================
// Small helpers
// ============================================================================

// A list under construction.
typedef struct {
    value_t *items;
    size_t n, cap;
} vlist_t;

// Append v; val_list_push owns v either way (it frees it on OOM)
static void vl_push(vlist_t *l, value_t v) {
    (void)val_list_push(&l->items, &l->n, &l->cap, v);
}

static value_t vl_finish(vlist_t *l) {
    value_t v = val_list(l->items, l->n);
    *l = (vlist_t){0};
    return v;
}

// {id, label[, detail]} -- the shape every choice in the tree has.
static value_t id_label(const char *id, const char *label, const char *detail) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(id ? id : ""));
    val_map_put(b, "label", val_str(label ? label : ""));
    if (detail && *detail)
        val_map_put(b, "detail", val_str(detail));
    return val_map_finish(b);
}

// The string member `key` of map `m`, or NULL when absent or not a string.
static const char *map_str(const value_t *m, const char *key) {
    const value_t *v = m ? value_map_get(m, key) : NULL;
    return (v && v->kind == VK_STRING) ? v->s : NULL;
}

bool machine_copy_str(char *dst, size_t size, const char *src) {
    return snprintf(dst, size, "%s", src ? src : "") < (int)size;
}

// "8 MB", "1.5 MB", "512 KB".
static void memory_label(uint32_t kb, char *buf, size_t len) {
    if (kb < 1024) {
        snprintf(buf, len, "%u KB", kb);
    } else if (kb % 1024 == 0) {
        snprintf(buf, len, "%u MB", kb / 1024);
    } else {
        // One decimal is all a real SIMM total needs (1.5 MB, 2.5 MB, 9.5 MB).
        unsigned tenths = (unsigned)((kb * 10u + 512u) / 1024u);
        snprintf(buf, len, "%u.%u MB", tenths / 10, tenths % 10);
    }
}

// ============================================================================
// Options
// ============================================================================
//
// Memory comes from the profile's RAM list, AppleTalk from the profile's
// seeding, the rest from the family's own declarations.  Each is presented
// through the same shape, so the dialog and the document treat them alike.

static const config_value_decl_t k_appletalk_values[] = {
    {.id = "active", .label = "Active"},
    {.id = "inactive", .label = "Inactive"},
    {.id = NULL},
};

// AppleTalk on/off: every Macintosh, default Active (decision D22).
static const config_option_decl_t k_appletalk_option = {
    .id = "appletalk",
    .label = "AppleTalk",
    .values = k_appletalk_values,
    .default_value = "active",
};

static const config_value_decl_t k_imagewriter_values[] = {
    {.id = "none", .label = "None"},
    {.id = "imagewriter", .label = "ImageWriter"},
    {.id = "imagewriter2", .label = "ImageWriter II"},
    {.id = NULL},
};

// The dot-matrix printer on a serial port (machine.printer): every
// machine, default none.  It goes on the port AppleTalk does not use
// (machine_serial_connect).
static const config_option_decl_t k_imagewriter_option = {
    .id = "imagewriter",
    .label = "ImageWriter",
    .detail = "A printer on the serial port AppleTalk does not use: the modem port while AppleTalk is active, "
              "else the printer port. Choose that port in the Chooser.",
    .values = k_imagewriter_values,
    .default_value = "none",
};
// The same on a machine with no AppleTalk option (the Lisa, whose AppleTalk
// cable is always on Serial B): Serial A.
static const config_option_decl_t k_imagewriter_option_serial_a = {
    .id = "imagewriter",
    .label = "ImageWriter",
    .detail = "A printer on Serial A. Connect it there in the Preferences' device connections.",
    .values = k_imagewriter_values,
    .default_value = "none",
};

static const config_value_decl_t k_video_rom_values[] = {
    {.id = "real", .label = "Real video ROM"},
    {.id = "generic", .label = "Generic video ROM"},
    {.id = NULL},
};
static const config_value_decl_t k_video_rom_values_generic[] = {
    {.id = "generic", .label = "Generic video ROM"},
    {.id = NULL},
};

#define VIDEO_ROM_DETAIL                                                                                               \
    "The built-in video's declaration ROM: the real one (when its ROM file is loaded) or the emulator's generic one."

// The built-in video's declaration ROM, on a machine whose built-in video
// is a NuBus pseudo-slot card that runs either ROM (the SE/30): the real one,
// offered (and the default) only while its .vrom is, or the generic one.
// Slot cards make the same choice by their two entries.
static const config_option_decl_t k_video_rom_option = {
    .id = "video_rom",
    .label = "Video ROM",
    .detail = VIDEO_ROM_DETAIL,
    .values = k_video_rom_values,
    .default_value = "real",
};
// The same without the real ROM offered: generic only.
static const config_option_decl_t k_video_rom_option_generic = {
    .id = "video_rom",
    .label = "Video ROM",
    .detail = VIDEO_ROM_DETAIL,
    .values = k_video_rom_values_generic,
    .default_value = "generic",
};

static const config_value_decl_t k_addressing_values[] = {
    {.id = "24", .label = "24-bit"},
    {.id = "32", .label = "32-bit"},
    {.id = NULL},
};

#define ADDRESSING_LABEL "Addressing"
#define ADDRESSING_DETAIL                                                                                              \
    "The Memory control panel's addressing mode, set before the first boot. Mac OS 7.6 and later need 32-bit, "        \
    "System 6 needs 24-bit."

// 24- or 32-bit addressing (MMFlags bit 0, written by the seeding step):
// every Macintosh whose PRAM family can run both (pram_defaults_t
// .addressing).  The default is the mode the family's own ROM selects.
static const config_option_decl_t k_addressing_24 = {
    .id = "addressing",
    .label = ADDRESSING_LABEL,
    .detail = ADDRESSING_DETAIL,
    .values = k_addressing_values,
    .default_value = "24",
};
static const config_option_decl_t k_addressing_32 = {
    .id = "addressing",
    .label = ADDRESSING_LABEL,
    .detail = ADDRESSING_DETAIL,
    .values = k_addressing_values,
    .default_value = "32",
};
// The ROMs that are not 32-bit clean: 32-bit addressing takes MODE32.
static const config_option_decl_t k_addressing_mode32 = {
    .id = "addressing",
    .label = ADDRESSING_LABEL,
    .detail = "The Memory control panel's addressing mode, set before the first boot. This ROM is not 32-bit clean: "
              "32-bit needs MODE32 on the startup disk.",
    .values = k_addressing_values,
    .default_value = "24",
};

static const config_option_decl_t *addressing_option(const hw_profile_t *p) {
    const pram_defaults_t *pd = p->pram;
    if (!pd)
        return NULL;
    switch (pd->addressing) {
    case PRAM_ADDRESSING_SELECTABLE:
        return (pd->mmflags & PRAM_MMFLAGS_32BIT) ? &k_addressing_32 : &k_addressing_24;
    case PRAM_ADDRESSING_MODE32:
        return &k_addressing_mode32;
    case PRAM_ADDRESSING_FIXED:
        break;
    }
    return NULL;
}

static const nubus_slot_decl_t *builtin_video_slot(const hw_profile_t *p);
static bool builtin_video_has_substitute(const hw_profile_t *p);
static bool builtin_video_rom_offered(const hw_profile_t *p);

// The family's declared options plus AppleTalk, the ImageWriter, the
// addressing mode and the built-in video's ROM, in
// display order (memory is separate: its values are computed).  Writes up
// to `max` and returns the count.
static int scalar_options(const hw_profile_t *p, const config_option_decl_t **out, int max) {
    int n = 0;
    for (const config_option_decl_t *o = p->options; o && o->id && n < max; o++)
        out[n++] = o;
    if (p->appletalk && n < max)
        out[n++] = &k_appletalk_option;
    if (n < max)
        out[n++] = p->appletalk ? &k_imagewriter_option : &k_imagewriter_option_serial_a;
    const config_option_decl_t *a = addressing_option(p);
    if (a && n < max)
        out[n++] = a;
    if (builtin_video_has_substitute(p) && n < max)
        out[n++] = builtin_video_rom_offered(p) ? &k_video_rom_option : &k_video_rom_option_generic;
    return n;
}

static bool option_has_value(const config_option_decl_t *o, const char *v) {
    for (const config_value_decl_t *x = o->values; x && x->id; x++) {
        if (strcmp(x->id, v) == 0)
            return true;
    }
    return false;
}

// The memory option as the tree shows it.
static value_t memory_option_value(const hw_profile_t *p) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str("memory"));
    val_map_put(b, "label", val_str("Memory"));
    val_map_put(b, "kind", val_str("choice"));
    vlist_t vals = {0};
    for (const uint32_t *r = p->ram_options; r && *r; r++) {
        char id[16], label[24];
        snprintf(id, sizeof id, "%u", *r);
        memory_label(*r, label, sizeof label);
        vl_push(&vals, id_label(id, label, NULL));
    }
    val_map_put(b, "values", vl_finish(&vals));
    char def[16];
    snprintf(def, sizeof def, "%u", p->ram_default / 1024u);
    val_map_put(b, "default", val_str(def));
    return val_map_finish(b);
}

static value_t option_value(const config_option_decl_t *o) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(o->id));
    val_map_put(b, "label", val_str(o->label));
    if (o->detail)
        val_map_put(b, "detail", val_str(o->detail));
    val_map_put(b, "kind", val_str("choice"));
    vlist_t vals = {0};
    for (const config_value_decl_t *v = o->values; v && v->id; v++)
        vl_push(&vals, id_label(v->id, v->label, v->detail));
    val_map_put(b, "values", vl_finish(&vals));
    val_map_put(b, "default", val_str(o->default_value));
    if (o->requires_value) {
        value_map_builder_t *r = val_map_new();
        val_map_put(r, "value", val_str(o->requires_value));
        val_map_put(r, "option", val_str(o->requires_option));
        val_map_put(r, "not", val_str(o->requires_not));
        val_map_put(b, "requires", val_map_finish(r));
    }
    return val_map_finish(b);
}

// ============================================================================
// Floppy positions
// ============================================================================

static const char *floppy_type_label(floppy_kind_t k) {
    switch (k) {
    case FLOPPY_400K:
        return "400K drive";
    case FLOPPY_800K:
        return "800K drive";
    case FLOPPY_HD:
        return "SuperDrive (1.4 MB)";
    }
    return "";
}

// The most positions a document records: the two a controller drives.
#define DOC_FLOPPIES_MAX 2

static const char *floppy_default_type(const floppy_slot_t *s) {
    return (s->optional && s->default_none) ? "none" : floppy_kind_to_string(s->kind);
}

// Position `i`'s drive, by its canonical path: drive[i] of the model's
// floppy controller.
static void floppy_drive_path(const hw_profile_t *p, int i, char *buf, size_t len) {
    snprintf(buf, len, "%s.drive[%d]", p->floppy_path ? p->floppy_path : "machine.floppy", i);
}

// ============================================================================
// Storage
// ============================================================================

// The bus a card in PCI socket `slot` (declared by `d`) brings, as a storage
// bus: a narrow SCSI bus (the card is ID 7), hard disks and CD-ROM drives, at
// the path the card's bus has, `<bridge>.slot[N].card.bus`.  One per slot
// number, its path that of the machine asked about last; whether the
// configuration actually seats a card with a bus there is check_card_buses'
// business.
static storage_bus_decl_t card_bus_decls[CARD_SCSI_SLOTS];

static const storage_bus_decl_t *card_bus_decl(const hw_profile_t *p, const pci_slot_decl_t *d) {
    static char paths[CARD_SCSI_SLOTS][80], labels[CARD_SCSI_SLOTS][32];
    int slot = d->slot;
    if (slot <= 0 || slot >= CARD_SCSI_SLOTS || !p->pci_bus_places)
        return NULL;
    storage_bus_decl_t *b = &card_bus_decls[slot];
    snprintf(paths[slot], sizeof paths[slot], "machine.%s.slot[%d].card.bus", p->pci_bus_places[d->bus], slot);
    if (!b->path) {
        snprintf(labels[slot], sizeof labels[slot], "SCSI card in PCI slot %d", slot);
        *b = (storage_bus_decl_t){.path = paths[slot],
                                  .label = labels[slot],
                                  .kind = STORAGE_KIND_SCSI,
                                  .units = 0x7Fu, // IDs 0-6
                                  .reserved = 0x80u, // ID 7 is the card
                                  .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD};
    }
    return b;
}

// The PCI slot whose card brings bus `b`, or 0 for a bus of the board.
static int card_bus_slot(const storage_bus_decl_t *b) {
    if (b < card_bus_decls || b >= card_bus_decls + CARD_SCSI_SLOTS)
        return 0;
    return (int)(b - card_bus_decls);
}

// The bus at `path` (a board's, or a PCI card's), or NULL.
static const storage_bus_decl_t *bus_by_path(const hw_profile_t *p, const char *path) {
    for (const storage_bus_decl_t *b = p->storage; path && b && b->path; b++) {
        if (strcmp(b->path, path) == 0)
            return b;
    }
    for (const pci_slot_decl_t *d = p->pci_slots; path && d && d->slot; d++) {
        const storage_bus_decl_t *b = d->kind == PCI_SLOT_SOCKET ? card_bus_decl(p, d) : NULL;
        if (b && strcmp(b->path, path) == 0)
            return b;
    }
    return NULL;
}

// The profile's storage bus number `i`, or NULL.
static const storage_bus_decl_t *bus_at(const hw_profile_t *p, int i) {
    for (int n = 0; p->storage && i >= 0 && p->storage[n].path; n++)
        if (n == i)
            return &p->storage[n];
    return NULL;
}

void machine_storage_bay_path(const storage_bus_decl_t *b, int unit, char *buf, size_t len) {
    if (b->kind == STORAGE_KIND_PROFILE)
        snprintf(buf, len, "%s", b->path); // the port's one bay
    else
        snprintf(buf, len, "%s.device[%d]", b->path, unit);
}

// What machine_bay_unit returns when the path is not in the bay.
#define BAY_UNIT_NONE (-1)

int machine_bay_unit(const char *bay, const char *bus_path) {
    if (!bay || !bus_path)
        return BAY_UNIT_NONE;
    size_t n = strlen(bus_path);
    if (strncmp(bay, bus_path, n) != 0 || strncmp(bay + n, ".device[", 8) != 0)
        return BAY_UNIT_NONE;
    const char *s = bay + n + 8;
    if (!isdigit((unsigned char)*s))
        return BAY_UNIT_NONE; // no sign, no blanks
    int u = 0, len = 0;
    if (sscanf(s, "%d%n", &u, &len) != 1 || strcmp(s + len, "]") != 0 || (len > 1 && s[0] == '0'))
        return BAY_UNIT_NONE; // and no leading zeros
    return u;
}

// Whether `bay` is unit `*unit` of bus `b` ("<path>.device[<unit>]").
static bool bay_on_bus(const storage_bus_decl_t *b, const char *bay, int *unit) {
    if (!b->path)
        return false;
    if (b->kind == STORAGE_KIND_PROFILE) {
        *unit = 0;
        return strcmp(bay, b->path) == 0;
    }
    int u = machine_bay_unit(bay, b->path);
    if (u < 0)
        return false;
    *unit = u;
    return true;
}

const storage_bus_decl_t *machine_storage_bay_find(const hw_profile_t *p, const char *bay, int *unit) {
    int u = 0;
    for (const storage_bus_decl_t *b = p->storage; bay && b && b->path; b++)
        if (bay_on_bus(b, bay, &u))
            return (*unit = u), b;
    for (const pci_slot_decl_t *d = p->pci_slots; bay && d && d->slot; d++) {
        const storage_bus_decl_t *b = d->kind == PCI_SLOT_SOCKET ? card_bus_decl(p, d) : NULL;
        if (b && bay_on_bus(b, bay, &u))
            return (*unit = u), b;
    }
    return NULL;
}

static value_t bad(const char *fmt, ...) __attribute__((format(printf, 1, 2))); // defined below

// Every storage device on a card's bus needs a card there that brings one:
// "machine.board.pci_bridge[0].slot[1].card.bus" is the SCSI bus of the
// 53C825A in PCI slot 1, and nothing without it.
static value_t check_card_buses(const hw_profile_t *p, const machine_slots_t *o, int n_storage,
                                const machine_storage_dev_t *storage) {
    for (int i = 0; i < n_storage; i++) {
        int unit = 0;
        const storage_bus_decl_t *b = machine_storage_bay_find(p, storage[i].bay, &unit);
        int slot = b ? card_bus_slot(b) : 0;
        if (!slot)
            continue;
        const char *card = NULL;
        for (int k = 0; k < o->n_slots; k++)
            if (o->slots[k].slot == slot && !o->slots[k].empty && o->slots[k].card[0])
                card = o->slots[k].card;
        bool emptied = false;
        for (int k = 0; k < o->n_slots; k++)
            emptied |= o->slots[k].slot == slot && o->slots[k].empty;
        for (const pci_slot_decl_t *d = p->pci_slots; !card && !emptied && d && d->slot; d++)
            if (d->slot == slot)
                card = d->default_card; // the socket's factory card
        const pci_card_kind_t *k = card ? pci_card_find(card) : NULL;
        if (!k || !k->brings_scsi_bus)
            return bad(
                "storage: \"%s\" needs a SCSI card in PCI slot %d (pci_card=sym53c825 or slots=\"%d=sym53c825\")",
                b->label, slot, slot);
    }
    return val_none();
}

// Unit `unit` of `b` as an attach bay: its path and the bus's label.
static media_bay_t bus_media_bay(const storage_bus_decl_t *b, int unit) {
    media_bay_t bay = {.label = b->label};
    machine_storage_bay_path(b, unit, bay.path, sizeof bay.path);
    return bay;
}

bool machine_storage_media_bay(const hw_profile_t *p, const char *bay, media_bay_t *out) {
    int unit = 0;
    const storage_bus_decl_t *b = machine_storage_bay_find(p, bay, &unit);
    if (!b)
        return false;
    *out = bus_media_bay(b, unit);
    return true;
}

int machine_storage_default_bays(const hw_profile_t *p, unsigned type, media_bay_t *out, int max) {
    int n = 0;
    for (const storage_device_decl_t *d = p ? p->default_storage : NULL; d && d->type && n < max; d++) {
        const storage_bus_decl_t *b = d->type == type ? bus_at(p, d->bus) : NULL;
        if (b)
            out[n++] = bus_media_bay(b, d->unit);
    }
    return n;
}

static const char *storage_kind_id(storage_kind_t k) {
    switch (k) {
    case STORAGE_KIND_SCSI:
        return "scsi";
    case STORAGE_KIND_ATA:
        return "ata";
    case STORAGE_KIND_PROFILE:
        return "profile";
    }
    return "scsi";
}

static const char *storage_bay_name(const storage_bus_decl_t *b, int unit) {
    for (const storage_bay_decl_t *y = b->bays; y && y->label; y++) {
        if (y->unit == unit)
            return y->label;
    }
    return NULL;
}

// A unit's position text: "ID 0 · Internal hard disk bay",
// "ID 3 · External", "ID 4"; "Master · Hard disk bay" on ATA; the bay name
// alone on the ProFile port.
static void storage_position(const storage_bus_decl_t *b, int unit, char *buf, size_t len);

// The same without the bay: "ID 0", "Master" -- what a narrow unit menu
// shows.  The ProFile port's one unit has no number, so it keeps its name.
static void storage_position_short(const storage_bus_decl_t *b, int unit, char *buf, size_t len) {
    switch (b->kind) {
    case STORAGE_KIND_PROFILE:
        storage_position(b, unit, buf, len);
        return;
    case STORAGE_KIND_ATA:
        snprintf(buf, len, "%s", unit == 0 ? "Master" : "Slave");
        return;
    case STORAGE_KIND_SCSI:
        snprintf(buf, len, "ID %d", unit);
        return;
    }
}

static void storage_position(const storage_bus_decl_t *b, int unit, char *buf, size_t len) {
    const char *bay = storage_bay_name(b, unit);
    const char *where = bay ? bay : (b->external_connector ? "External" : NULL);
    switch (b->kind) {
    case STORAGE_KIND_PROFILE:
        snprintf(buf, len, "%s", where ? where : "External");
        return;
    case STORAGE_KIND_ATA: {
        const char *who = unit == 0 ? "Master" : "Slave";
        if (bay)
            snprintf(buf, len, "%s \xc2\xb7 %s", who, bay);
        else
            snprintf(buf, len, "%s", who);
        return;
    }
    case STORAGE_KIND_SCSI:
        if (where)
            snprintf(buf, len, "ID %d \xc2\xb7 %s", unit, where);
        else
            snprintf(buf, len, "ID %d", unit);
        return;
    }
}

// A bay's labels on model `p` (machine_bay_label's, for a model that need
// not be the running one: the description of a machine being resolved).
static void bay_label_on(const hw_profile_t *p, const char *bay, char *label, size_t label_len, char *position,
                         size_t position_len) {
    if (label_len)
        label[0] = '\0';
    if (position_len)
        position[0] = '\0';
    if (!p || !bay)
        return;
    // A floppy drive is named by its position alone: it is its own bay
    int n = 0;
    for (const floppy_slot_t *s = p->floppy_slots; s && s->label; s++, n++) {
        char drive[MACHINE_STORAGE_BAY_MAX];
        floppy_drive_path(p, n, drive, sizeof drive);
        if (strcmp(drive, bay) == 0) {
            snprintf(label, label_len, "%s", s->label);
            snprintf(position, position_len, "%s", s->label);
            return;
        }
    }
    int unit = 0;
    const storage_bus_decl_t *b = machine_storage_bay_find(p, bay, &unit);
    if (!b)
        return;
    storage_position(b, unit, label, label_len);
    const char *bus = b->label ? b->label : b->path;
    if (label[0])
        snprintf(position, position_len, "%s \xc2\xb7 %s", bus, label);
    else
        snprintf(position, position_len, "%s", bus);
}

void machine_bay_label(const char *bay, char *label, size_t label_len, char *position, size_t position_len) {
    config_t *cfg = system_running();
    bay_label_on(cfg ? cfg->machine : NULL, bay, label, label_len, position, position_len);
}

unsigned machine_bay_type(const char *bay) {
    config_t *cfg = system_running();
    return cfg && bay ? machine_desc_bay_type(cfg->desc, bay) : 0;
}

static const char *storage_type_id(unsigned type) {
    return type == STORAGE_DEV_CD ? "cd" : "hd";
}

static const char *storage_type_label(unsigned type) {
    return type == STORAGE_DEV_CD ? "CD-ROM drive" : "Hard disk";
}

static bool storage_type_parse(const char *s, unsigned *out) {
    if (s && strcmp(s, "hd") == 0)
        return (*out = STORAGE_DEV_HD), true;
    if (s && strcmp(s, "cd") == 0)
        return (*out = STORAGE_DEV_CD), true;
    return false;
}

static int unit_count(const storage_bus_decl_t *b) {
    return b->kind == STORAGE_KIND_SCSI ? (b->wide ? 16 : 8) : b->kind == STORAGE_KIND_ATA ? 2 : 1;
}

// One blank hard disk a bus's drives take, as the Create dialog offers it:
// its label, the `kind` and `size` files.create makes it with, and the file
// name's stem and extension.
static value_t blank_disk(const char *label, const char *kind, uint64_t size, const char *name, const char *ext) {
    value_map_builder_t *m = val_map_new();
    val_map_put(m, "label", val_str(label));
    val_map_put(m, "kind", val_str(kind));
    val_map_put(m, "size", val_uint(8, size));
    val_map_put(m, "name", val_str(name));
    val_map_put(m, "ext", val_str(ext));
    return val_map_finish(m);
}

// The largest hard disk offered: what a six-byte READ(6)'s 21-bit block
// address reaches.  Apple HD SC Setup verifies a disk with READ(6), and can't
// initialise a larger one.
#define BLANK_HD_MAX_BYTES ((uint64_t)(1u << 21) * 512u)

// The blank hard disks the bus's drives take: the ProFile port's raw
// 532-byte-block images of the drives the port reports itself as (the 5 MB
// and the 10 MB ProFile); every other bus a 512-byte-block image of a
// catalogue drive (the largest of each label, no larger than
// BLANK_HD_MAX_BYTES), stored as UDIF.
static value_t blank_disks_value(const storage_bus_decl_t *b) {
    vlist_t l = {0};
    if (!(b->accepts & STORAGE_DEV_HD))
        return vl_finish(&l);
    if (b->kind == STORAGE_KIND_PROFILE) {
        vl_push(&l, blank_disk("5 MB ProFile (9728 blocks)", "profile", 9728u * 512u, "blank_profile_5MB", ".image"));
        vl_push(&l,
                blank_disk("10 MB ProFile (19456 blocks)", "profile", 19456u * 512u, "blank_profile_10MB", ".image"));
        return vl_finish(&l);
    }
    int n = drive_catalog_count();
    for (int i = 0; i < n; i++) {
        const struct drive_model *md = drive_catalog_get(i);
        bool superseded = false;
        for (int j = 0; j < n && !superseded; j++) {
            const struct drive_model *o = drive_catalog_get(j);
            superseded =
                j != i && strcmp(o->label, md->label) == 0 && (o->size > md->size || (o->size == md->size && j < i));
        }
        if (superseded)
            continue;
        uint64_t size = md->size < BLANK_HD_MAX_BYTES ? md->size : BLANK_HD_MAX_BYTES;
        unsigned mb = (unsigned)((size + 512u * 1024u) / (1024u * 1024u));
        char label[64], name[32];
        snprintf(label, sizeof label, "%u MB (%s)", mb, md->label);
        snprintf(name, sizeof name, "blank_%uMB", mb);
        vl_push(&l, blank_disk(label, "hd", size, name, ".dmg"));
    }
    return vl_finish(&l);
}

static value_t storage_bus_value(const hw_profile_t *p, const storage_bus_decl_t *b, bool card) {
    value_map_builder_t *m = val_map_new();
    // The bus's canonical path; each unit's bay is "<path>.device[<unit>]"
    // (the ProFile port's path is its one bay's), as every unit lists it.
    val_map_put(m, "path", val_str(b->path));
    // A card's bus exists only while a card that brings one is in its slot
    // (catalog cards' scsi_bus): a frontend shows it then.
    if (card) {
        char slot[16];
        machine_slot_id(true, card_bus_slot(b), slot, sizeof slot);
        val_map_put(m, "card_slot", val_str(slot));
    }
    val_map_put(m, "label", val_str(b->label));
    if (b->detail)
        val_map_put(m, "detail", val_str(b->detail));
    val_map_put(m, "kind", val_str(storage_kind_id(b->kind)));
    if (b->kind == STORAGE_KIND_SCSI)
        val_map_put(m, "width", val_str(b->wide ? "wide" : "narrow"));
    // Every unit a device may use, with the position text the core composes.
    vlist_t units = {0}, reserved = {0}, bays = {0}, accepts = {0}, shares = {0};
    for (int u = 0; u < unit_count(b); u++) {
        if (b->reserved & (1u << u)) {
            vl_push(&reserved, val_int(u));
            continue;
        }
        if (!(b->units & (1u << u)))
            continue;
        char pos[64], bay[MACHINE_STORAGE_BAY_MAX];
        storage_position(b, u, pos, sizeof pos);
        machine_storage_bay_path(b, u, bay, sizeof bay);
        value_map_builder_t *ub = val_map_new();
        val_map_put(ub, "unit", val_int(u));
        val_map_put(ub, "bay", val_str(bay));
        val_map_put(ub, "label", val_str(pos));
        storage_position_short(b, u, pos, sizeof pos);
        val_map_put(ub, "short", val_str(pos));
        vl_push(&units, val_map_finish(ub));
    }
    for (const storage_bay_decl_t *y = b->bays; y && y->label; y++) {
        value_map_builder_t *yb = val_map_new();
        val_map_put(yb, "unit", val_int(y->unit));
        val_map_put(yb, "label", val_str(y->label));
        vl_push(&bays, val_map_finish(yb));
    }
    if (b->accepts & STORAGE_DEV_HD)
        vl_push(&accepts, id_label("hd", storage_type_label(STORAGE_DEV_HD), NULL));
    if (b->accepts & STORAGE_DEV_CD)
        vl_push(&accepts, id_label("cd", storage_type_label(STORAGE_DEV_CD), NULL));
    const storage_bus_decl_t *sh = b->shares_units_with ? bus_by_path(p, b->shares_units_with) : NULL;
    if (sh)
        vl_push(&shares, val_str(sh->path));
    val_map_put(m, "units", vl_finish(&units));
    val_map_put(m, "reserved", vl_finish(&reserved));
    val_map_put(m, "shares_units_with", vl_finish(&shares));
    val_map_put(m, "external_connector", val_bool(b->external_connector));
    val_map_put(m, "bays", vl_finish(&bays));
    val_map_put(m, "accepts", vl_finish(&accepts));
    val_map_put(m, "startup", val_bool(b->startup_ok));
    val_map_put(m, "mac_os_x", val_bool(b->mac_os_x_ok));
    val_map_put(m, "blank_disks", blank_disks_value(b));
    return val_map_finish(m);
}

// ============================================================================
// Slots and cards
// ============================================================================

void machine_slot_id(bool pci, int slot, char *buf, size_t len) {
    if (pci)
        snprintf(buf, len, "pci_%d", slot);
    else
        snprintf(buf, len, "nubus_%x", slot);
}

// Parse a slot id of this model's bus into its slot number.
static bool slot_id_parse(const hw_profile_t *p, const char *id, bool *pci, int *slot) {
    if (!id)
        return false;
    char buf[16];
    if (p->nubus_slots) {
        for (const nubus_slot_decl_t *d = p->nubus_slots; d->slot; d++) {
            if (d->kind != NUBUS_SLOT_SOCKET && d->kind != NUBUS_SLOT_BUILTIN)
                continue;
            machine_slot_id(false, d->slot, buf, sizeof buf);
            if (strcmp(buf, id) == 0)
                return (*pci = false), (*slot = d->slot), true;
        }
    }
    if (p->pci_slots) {
        for (const pci_slot_decl_t *d = p->pci_slots; d->slot; d++) {
            machine_slot_id(true, d->slot, buf, sizeof buf);
            if (strcmp(buf, id) == 0)
                return (*pci = true), (*slot = d->slot), true;
        }
    }
    return false;
}

// A socket of either bus, as the tree and the document see it.
typedef struct {
    bool pci;
    int slot;
    char id[16];
    const char *label;
    char detail[32];
    int fill_order;
    int excludes; // a slot number, 0 = none
    const char *default_card;
    const nubus_slot_decl_t *decl; // a NuBus socket's declaration
    // A socket an option's value adds (profile_option_tables_t): the
    // option and the value it needs; NULL for the profile's own.
    const char *requires_option, *requires_value;
} socket_t;

#define SOCKETS_MAX 16

// Every user socket of the model, in declaration order.
static int model_sockets(const hw_profile_t *p, socket_t *out, int max) {
    int n = 0;
    for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot && n < max; d++) {
        if (d->kind != NUBUS_SLOT_SOCKET)
            continue;
        socket_t *s = &out[n++];
        *s = (socket_t){.pci = false, .slot = d->slot, .fill_order = d->fill_order, .excludes = d->excludes, .decl = d};
        machine_slot_id(false, d->slot, s->id, sizeof s->id);
        s->label = d->label;
        snprintf(s->detail, sizeof s->detail, "Slot ID $%X", d->slot);
        s->default_card = d->default_card;
    }
    for (const pci_slot_decl_t *d = p->pci_slots; d && d->slot && n < max; d++) {
        if (d->kind != PCI_SLOT_SOCKET)
            continue;
        socket_t *s = &out[n++];
        *s = (socket_t){.pci = true, .slot = d->slot, .fill_order = d->fill_order};
        machine_slot_id(true, d->slot, s->id, sizeof s->id);
        s->label = d->label;
        snprintf(s->detail, sizeof s->detail, "%s", d->detail ? d->detail : "");
        s->default_card = d->default_card;
    }
    return n;
}

// Every socket catalog.profile lists: the model's own (its profile as its
// options' defaults make it), then each socket an option's value adds, with
// that option and value.
static int catalog_sockets(const hw_profile_t *p, socket_t *out, int max) {
    hw_profile_t buf;
    const hw_profile_t *def = machine_profile_configure(p, NULL, NULL, &buf);
    int n = model_sockets(def, out, max);
    for (const profile_option_tables_t *t = p->option_tables; t && t->option; t++) {
        hw_profile_t with = *p;
        with.nubus_slots = t->nubus_slots;
        socket_t add[SOCKETS_MAX];
        int na = t->nubus_slots ? model_sockets(&with, add, SOCKETS_MAX) : 0;
        for (int i = 0; i < na && n < max; i++) {
            bool known = false;
            for (int k = 0; k < n && !known; k++)
                known = !out[k].pci && out[k].slot == add[i].slot;
            if (known)
                continue;
            out[n] = add[i];
            out[n].requires_option = t->option;
            out[n].requires_value = t->value;
            n++;
        }
    }
    return n;
}

// The card class a kind presents: every NuBus kind with monitors is a
// display card; a PCI kind says so itself.
static const char *nubus_card_group(const nubus_card_kind_t *k) {
    return k->monitors ? "display" : "other";
}

static const char *pci_class(const pci_card_kind_t *k) {
    return k->card_class ? k->card_class : (k->monitors ? "display" : "other");
}

// The catalogue ids a monitor table covers, each once, in table order.
static int table_monitors(const nubus_monitor_t *t, const char **out, int max) {
    int n = 0;
    for (const nubus_monitor_t *m = t; m && m->id; m++) {
        if (!m->monitor)
            continue;
        bool seen = false;
        for (int i = 0; i < n; i++)
            seen |= strcmp(out[i], m->monitor) == 0;
        if (!seen && n < max)
            out[n++] = m->monitor;
    }
    return n;
}

#define MONITORS_MAX 24

// The video modes a NuBus card can be told to start up in, per monitor:
// {monitor: [{id: "WxHxD", label}]}.  Only the NuBus display cards seed a
// startup mode today (their slot PRAM record), so only they have modes.
// `max_depth`: the deepest the machine can start up in.
static value_t card_modes_value(const nubus_monitor_t *t, int max_depth) {
    value_map_builder_t *b = val_map_new();
    const char *mons[MONITORS_MAX];
    int nm = table_monitors(t, mons, MONITORS_MAX);
    for (int i = 0; i < nm; i++) {
        const monitor_catalog_entry_t *cat = monitor_catalog_find(mons[i]);
        vlist_t modes = {0};
        for (const nubus_monitor_t *m = t; m && m->id; m++) {
            if (!m->monitor || strcmp(m->monitor, mons[i]) != 0)
                continue;
            for (const int *d = m->depths; d && *d; d++) {
                if (*d > max_depth)
                    continue;
                char id[32], label[64];
                snprintf(id, sizeof id, "%ux%ux%d", m->width, m->height, *d);
                monitor_mode_label(cat, m->width, m->height, *d, label, sizeof label);
                vl_push(&modes, id_label(id, label, NULL));
            }
        }
        val_map_put(b, mons[i], vl_finish(&modes));
    }
    return val_map_finish(b);
}

// One option of a PCI card, as the tree shows it.  The card's monitor is not
// one: the Monitor section owns it.
static value_t pci_option_value(const pci_card_option_t *o) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(o->key));
    val_map_put(b, "label", val_str(o->label ? o->label : o->key));
    val_map_put(b, "kind", val_str("choice"));
    vlist_t vals = {0};
    for (size_t i = 0; o->values && o->values[i]; i++) {
        if (o->value_offered && !o->value_offered(o->values[i]))
            continue;
        vl_push(&vals, id_label(o->values[i], (o->labels && o->labels[i]) ? o->labels[i] : o->values[i], NULL));
    }
    val_map_put(b, "values", vl_finish(&vals));
    val_map_put(b, "default", val_str(o->default_value ? o->default_value : ""));
    return val_map_finish(b);
}

// A card's availability with the ROMs offered now: ok, substitute
// (the emulator's generated declaration ROM stands in), or unavailable.
typedef enum { CARD_OK, CARD_SUBSTITUTE, CARD_UNAVAILABLE } card_status_t;

static card_status_t nubus_status(const nubus_card_kind_t *k) {
    if (!k->requires_vrom || vrom_card_resolvable(k->id, NULL))
        return CARD_OK;
    return k->substitute ? CARD_SUBSTITUTE : CARD_UNAVAILABLE;
}

// A NuBus card that runs either Apple's declaration ROM or the emulator's
// generated one is two entries, as in v0.8.0: "<card> (real video
// ROM)", the card's own id, listed only while its ROM is offered; and
// "<card> (generic video ROM)", id + GENERIC_SUFFIX, always.  A document
// naming the generic one seats the card with rom=substitute.
#define GENERIC_SUFFIX "_generic"
#define GENERIC_LABEL  " (generic video ROM)"
#define REAL_LABEL     " (real video ROM)"

static bool nubus_has_generic(const nubus_card_kind_t *k) {
    return k && k->requires_vrom && k->substitute;
}

// The card kind `id` is the generic variant of, or NULL.
static const nubus_card_kind_t *nubus_generic_base(const char *id) {
    size_t n = id ? strlen(id) : 0, sn = sizeof GENERIC_SUFFIX - 1;
    if (n <= sn || strcmp(id + n - sn, GENERIC_SUFFIX) != 0)
        return NULL;
    char base[64];
    if (n - sn >= sizeof base)
        return NULL;
    memcpy(base, id, n - sn);
    base[n - sn] = '\0';
    const nubus_card_kind_t *k = nubus_card_find(base);
    return nubus_has_generic(k) ? k : NULL;
}

static card_status_t pci_status(const pci_card_kind_t *k) {
    if (!k->requires_prom || prom_card_resolvable(pci_card_rom_id(k), NULL))
        return CARD_OK;
    return CARD_UNAVAILABLE;
}

static void put_status(value_map_builder_t *b, card_status_t st, bool pci) {
    static const char *const names[] = {"ok", "substitute", "unavailable"};
    val_map_put(b, "status", val_str(names[st]));
    if (st == CARD_SUBSTITUTE)
        val_map_put(b, "reason",
                    val_str("Using the emulator's substitute ROM \xe2\x80\x94 upload the card's ROM to use Apple's."));
    else if (st == CARD_UNAVAILABLE)
        val_map_put(
            b, "reason",
            val_str(pci ? "Needs the card's expansion ROM (.prom)" : "Needs the card's declaration ROM (.vrom)"));
}

static value_t monitor_ids_value(const char *const *ids, int n) {
    vlist_t l = {0};
    for (int i = 0; i < n; i++)
        vl_push(&l, val_str(ids[i]));
    return vl_finish(&l);
}

// The deepest video mode the machine's ROM starts a card up in.  The ROMs that
// are not 32-bit clean predate 32-Bit QuickDraw: told to start in a direct
// depth, they come up in black and white.
static int max_startup_depth(const hw_profile_t *p) {
    return (p->pram && p->pram->addressing == PRAM_ADDRESSING_MODE32) ? 8 : 32;
}

// One NuBus card entry of the tree.  `variant_of` names the card a generic
// variant runs (it needs no ROM file and drives the generated ROM's
// monitors); NULL for the card itself.  Takes `fits`.
static value_t nubus_card_entry(const hw_profile_t *p, const nubus_card_kind_t *k, const char *id, const char *label,
                                const char *variant_of, value_t fits) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(id));
    val_map_put(b, "label", val_str(label));
    val_map_put(b, "class", val_str(nubus_card_group(k)));
    val_map_put(b, "fits", fits);
    if (variant_of)
        val_map_put(b, "variant_of", val_str(variant_of));
    if (k->requires_vrom && !variant_of) {
        value_map_builder_t *r = val_map_new();
        val_map_put(r, "kind", val_str("vrom"));
        val_map_put(r, "substitute", val_bool(k->substitute));
        val_map_put(b, "rom", val_map_finish(r));
    } else {
        val_map_put(b, "rom", val_none());
    }
    put_status(b, variant_of ? CARD_OK : nubus_status(k), false);
    const nubus_monitor_t *t = nubus_kind_monitors(k, variant_of != NULL);
    const char *mons[MONITORS_MAX];
    int nm = table_monitors(t, mons, MONITORS_MAX);
    val_map_put(b, "monitors", monitor_ids_value(mons, nm));
    val_map_put(b, "modes", card_modes_value(t, max_startup_depth(p)));
    val_map_put(b, "options", val_list(NULL, 0));
    return val_map_finish(b);
}

// Every card kind that fits at least one socket of the model, once (a card
// with both ROMs once per ROM).
static value_t cards_value(const hw_profile_t *p, const socket_t *socks, int ns) {
    vlist_t cards = {0};
    for (const nubus_card_kind_t *const *k = nubus_card_registry(); *k; k++) {
        vlist_t fits = {0};
        for (int i = 0; i < ns; i++) {
            if (socks[i].pci)
                continue;
            const nubus_slot_decl_t *d = socks[i].decl;
            if (d && nubus_card_fits_socket(d, *k))
                vl_push(&fits, val_str(socks[i].id));
        }
        if (!fits.n) {
            value_t tmp = vl_finish(&fits);
            value_free(&tmp);
            continue;
        }
        value_t fits_v = vl_finish(&fits);
        if (!nubus_has_generic(*k)) {
            vl_push(&cards, nubus_card_entry(p, *k, (*k)->id, (*k)->display_name, NULL, fits_v));
            continue;
        }
        // A card that runs either ROM is listed once per ROM: on its
        // real declaration ROM only while that is offered, on the generic
        // (generated) one always
        char id[64], label[128];
        if (nubus_status(*k) == CARD_OK) {
            snprintf(label, sizeof label, "%s" REAL_LABEL, (*k)->display_name);
            vl_push(&cards, nubus_card_entry(p, *k, (*k)->id, label, NULL, value_dup(&fits_v)));
        }
        snprintf(id, sizeof id, "%s" GENERIC_SUFFIX, (*k)->id);
        snprintf(label, sizeof label, "%s" GENERIC_LABEL, (*k)->display_name);
        vl_push(&cards, nubus_card_entry(p, *k, id, label, (*k)->id, fits_v));
    }
    for (const pci_card_kind_t *const *k = pci_card_registry(); *k; k++) {
        if ((*k)->variant_of)
            continue; // reached through another card's option
        if ((*k)->offered && !(*k)->offered())
            continue;
        vlist_t fits = {0};
        for (int i = 0; i < ns; i++) {
            if (!socks[i].pci)
                continue;
            const pci_slot_decl_t *d = NULL;
            for (const pci_slot_decl_t *x = p->pci_slots; x->slot; x++)
                if (x->slot == socks[i].slot)
                    d = x;
            if (d && pci_card_fits_socket(d, *k))
                vl_push(&fits, val_str(socks[i].id));
        }
        if (!fits.n) {
            value_t tmp = vl_finish(&fits);
            value_free(&tmp);
            continue;
        }
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "id", val_str((*k)->id));
        val_map_put(b, "label", val_str((*k)->display_name));
        val_map_put(b, "class", val_str(pci_class(*k)));
        val_map_put(b, "fits", vl_finish(&fits));
        // The card brings a SCSI bus of its own: storage bus "<its slot id>".
        if ((*k)->brings_scsi_bus)
            val_map_put(b, "scsi_bus", val_bool(true));
        if ((*k)->requires_prom) {
            value_map_builder_t *r = val_map_new();
            val_map_put(r, "kind", val_str("prom"));
            val_map_put(r, "substitute", val_bool(false));
            val_map_put(b, "rom", val_map_finish(r));
        } else {
            val_map_put(b, "rom", val_none());
        }
        put_status(b, pci_status(*k), true);
        const char *mons[MONITORS_MAX];
        int nm = table_monitors((*k)->monitors, mons, MONITORS_MAX);
        val_map_put(b, "monitors", monitor_ids_value(mons, nm));
        val_map_put(b, "modes", val_map_finish(val_map_new()));
        vlist_t opts = {0};
        for (const pci_card_option_t *o = (*k)->options; o && o->key; o++)
            vl_push(&opts, pci_option_value(o));
        val_map_put(b, "options", vl_finish(&opts));
        vl_push(&cards, val_map_finish(b));
    }
    return vl_finish(&cards);
}

static value_t slots_value(const socket_t *socks, int ns) {
    vlist_t l = {0};
    for (int i = 0; i < ns; i++) {
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "id", val_str(socks[i].id));
        val_map_put(b, "label", val_str(socks[i].label ? socks[i].label : socks[i].id));
        if (socks[i].detail[0])
            val_map_put(b, "detail", val_str(socks[i].detail));
        val_map_put(b, "bus", val_str(socks[i].pci ? "pci" : "nubus"));
        val_map_put(b, "kind", val_str("socket"));
        vlist_t ex = {0};
        if (socks[i].excludes) {
            char id[16];
            machine_slot_id(false, socks[i].excludes, id, sizeof id);
            vl_push(&ex, val_str(id));
        }
        // An exclusion holds both ways: list it on the other slot too.
        for (int j = 0; j < ns; j++) {
            if (j != i && !socks[j].pci && socks[j].excludes == socks[i].slot && !socks[i].pci)
                vl_push(&ex, val_str(socks[j].id));
        }
        val_map_put(b, "excludes", vl_finish(&ex));
        // Apple's order first, then declaration order.
        val_map_put(b, "fill_order", val_int(socks[i].fill_order ? socks[i].fill_order : 100 + i));
        // A socket an option's value adds exists only with that value
        if (socks[i].requires_option) {
            value_map_builder_t *r = val_map_new();
            val_map_put(r, "option", val_str(socks[i].requires_option));
            val_map_put(r, "value", val_str(socks[i].requires_value));
            val_map_put(b, "requires", val_map_finish(r));
        }
        vl_push(&l, val_map_finish(b));
    }
    return vl_finish(&l);
}

// ============================================================================
// The built-in display device
// ============================================================================

// The machine's BUILTIN NuBus pseudo-slot holding its video, or NULL.
static const nubus_slot_decl_t *builtin_video_slot(const hw_profile_t *p) {
    for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot; d++) {
        if (d->kind != NUBUS_SLOT_BUILTIN)
            continue;
        const nubus_card_kind_t *k = nubus_card_find(d->builtin_card_id);
        if (k && k->monitors)
            return d;
    }
    return NULL;
}

// Does the machine's built-in video run a declaration ROM it has a
// substitute for (the SE/30's), so its ROM is a choice?
static bool builtin_video_has_substitute(const hw_profile_t *p) {
    const nubus_slot_decl_t *d = builtin_video_slot(p);
    return d && nubus_has_generic(nubus_card_find(d->builtin_card_id));
}

// Is the built-in video's real declaration ROM offered now?
static bool builtin_video_rom_offered(const hw_profile_t *p) {
    const nubus_slot_decl_t *d = builtin_video_slot(p);
    return d && vrom_card_resolvable(d->builtin_card_id, NULL);
}

// The monitor rows of the built-in port, where they are a card kind's
// (builtin_video_desc_t.slot_monitors): its BUILTIN NuBus pseudo-slot's card,
// else its BUILTIN PCI device's.  NULL otherwise.
static const nubus_monitor_t *builtin_rows(const hw_profile_t *p) {
    if (!p->builtin_video || !p->builtin_video->slot_monitors)
        return NULL;
    const nubus_slot_decl_t *d = builtin_video_slot(p);
    if (d)
        return nubus_card_find(d->builtin_card_id)->monitors;
    for (const pci_slot_decl_t *x = p->pci_slots; x && x->slot; x++) {
        const pci_card_kind_t *k = x->kind == PCI_SLOT_BUILTIN ? pci_card_find(x->builtin_card_id) : NULL;
        if (k && pci_card_monitors(k))
            return pci_card_monitors(k);
    }
    return NULL;
}

// The built-in port's row for catalogue monitor `mon`, or NULL (none).
static const nubus_monitor_t *builtin_row(const hw_profile_t *p, const char *mon) {
    for (const nubus_monitor_t *m = builtin_rows(p); m && m->id; m++)
        if (m->monitor && strcmp(m->monitor, mon) == 0)
            return m;
    return NULL;
}

// The catalogue ids the built-in port takes, "none" left out.
static int builtin_monitors(const hw_profile_t *p, const char **out, int max) {
    const builtin_video_desc_t *bv = p->builtin_video;
    if (!bv)
        return 0;
    if (bv->slot_monitors)
        return table_monitors(builtin_rows(p), out, max);
    int n = 0;
    const char *id = NULL, *mon = NULL;
    for (size_t i = 0; bv->monitor_at && bv->monitor_at(i, &id, &mon) && n < max; i++) {
        if (strcmp(mon, MONITOR_NONE) != 0)
            out[n++] = mon;
    }
    return n;
}

// The default monitor of the built-in port.
static const char *builtin_default_monitor(const hw_profile_t *p) {
    const char *mons[MONITORS_MAX];
    int n = builtin_monitors(p, mons, MONITORS_MAX);
    const char *d = p->builtin_video ? p->builtin_video->default_monitor : NULL;
    for (int i = 0; d && i < n; i++)
        if (strcmp(mons[i], d) == 0)
            return d;
    return n ? mons[0] : NULL;
}

// The built-in port's startup modes on catalogue monitor `mon`, or NULL.
static const builtin_startup_t *builtin_startup_row(const hw_profile_t *p, const char *mon) {
    const builtin_video_desc_t *bv = p->builtin_video;
    for (const builtin_startup_t *r = bv ? bv->startup : NULL; r && r->monitor; r++)
        if (strcmp(r->monitor, mon) == 0)
            return r;
    return NULL;
}

// The built-in port's startup modes, by monitor, as the tree lists a card's.
static value_t builtin_modes_value(const hw_profile_t *p) {
    value_map_builder_t *b = val_map_new();
    for (const builtin_startup_t *r = p->builtin_video->startup; r && r->monitor; r++) {
        const monitor_catalog_entry_t *cat = monitor_catalog_find(r->monitor);
        vlist_t modes = {0};
        for (const builtin_startup_mode_t *m = r->modes; m->depth; m++) {
            char id[32], label[64];
            snprintf(id, sizeof id, "%ux%ux%d", r->width, r->height, m->depth);
            monitor_mode_label(cat, r->width, r->height, m->depth, label, sizeof label);
            vl_push(&modes, id_label(id, label, NULL));
        }
        val_map_put(b, r->monitor, vl_finish(&modes));
    }
    return val_map_finish(b);
}

static value_t displays_value(const hw_profile_t *p) {
    value_map_builder_t *b = val_map_new();
    if (p->builtin_video) {
        value_map_builder_t *d = val_map_new();
        val_map_put(d, "id", val_str("builtin"));
        val_map_put(d, "label", val_str("Built-in video"));
        if (p->builtin_video->detail)
            val_map_put(d, "detail", val_str(p->builtin_video->detail));
        const char *mons[MONITORS_MAX];
        int n = builtin_monitors(p, mons, MONITORS_MAX);
        val_map_put(d, "monitors", monitor_ids_value(mons, n));
        val_map_put(d, "default_monitor", val_str(builtin_default_monitor(p) ? builtin_default_monitor(p) : ""));
        val_map_put(d, "modes", builtin_modes_value(p));
        val_map_put(d, "options", val_list(NULL, 0));
        val_map_put(b, "builtin", val_map_finish(d));
    } else {
        val_map_put(b, "builtin", val_none());
    }
    val_map_put(b, "max_connected", val_int(1));
    return val_map_finish(b);
}

// The catalogue entries this model's devices can show, for their labels and
// geometry: every monitor any display device or fitting card lists.
static value_t monitors_value(const hw_profile_t *p, const socket_t *socks, int ns) {
    const char *ids[64];
    int n = 0;
    const char *mons[MONITORS_MAX];
    int nm = builtin_monitors(p, mons, MONITORS_MAX);
    for (int i = 0; i < nm && n < 64; i++)
        ids[n++] = mons[i];
    bool has_nubus = false, has_pci = false;
    for (int i = 0; i < ns; i++)
        socks[i].pci ? (has_pci = true) : (has_nubus = true);
    if (has_nubus) {
        for (const nubus_card_kind_t *const *k = nubus_card_registry(); *k; k++) {
            if ((*k)->attach != CARD_ATTACH_NUBUS)
                continue;
            nm = table_monitors((*k)->monitors, mons, MONITORS_MAX);
            for (int i = 0; i < nm && n < 64; i++)
                ids[n++] = mons[i];
        }
    }
    if (has_pci) {
        for (const pci_card_kind_t *const *k = pci_card_registry(); *k; k++) {
            if ((*k)->attach != PCI_ATTACH_PCI)
                continue;
            nm = table_monitors((*k)->monitors, mons, MONITORS_MAX);
            for (int i = 0; i < nm && n < 64; i++)
                ids[n++] = mons[i];
        }
    }
    vlist_t l = {0};
    for (const monitor_catalog_entry_t *m = monitor_catalog_all(); m->id; m++) {
        bool used = false;
        for (int i = 0; i < n; i++)
            used |= strcmp(ids[i], m->id) == 0;
        if (!used)
            continue;
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "id", val_str(m->id));
        val_map_put(b, "label", val_str(m->label));
        val_map_put(b, "width", val_int(m->width));
        val_map_put(b, "height", val_int(m->height));
        vl_push(&l, val_map_finish(b));
    }
    return vl_finish(&l);
}

// ============================================================================
// The normalised document
// ============================================================================
//
// What a configuration document says once every absent node has taken its
// default.  Defaults, the legacy arguments and a caller's document all become
// one of these; it is validated and turned into build options from here.

typedef struct {
    bool pci;
    int slot;
    char card[32]; // the card kind (a generic variant names its card here)
    bool generic; // the card's substitute-ROM variant: rom=substitute
    int n_options;
    slot_option_t options[SLOT_OPTIONS_MAX];
} doc_card_t;

typedef struct {
    char device[16]; // "builtin" or a slot id
    char monitor[24]; // catalogue id, "none" when unplugged
    char mode[24]; // "WxHxD", "" = the device's own default
} doc_display_t;

typedef struct {
    uint32_t ram_kb;
    int n_options;
    machine_option_value_t options[MACHINE_OPTIONS_MAX];
    int n_floppies;
    char floppy[DOC_FLOPPIES_MAX][8];
    int n_storage;
    machine_storage_dev_t storage[MACHINE_STORAGE_MAX];
    machine_startup_t startup;
    // The cards: given by the document (cards_given), or left to the slots'
    // declared defaults and the legacy arguments.
    bool cards_given;
    int n_cards;
    doc_card_t cards[SOCKETS_MAX];
    int n_displays;
    doc_display_t displays[SOCKETS_MAX + 1];
} doc_t;

// What first_of_type returns when the defaults have no device of the type.
#define DEVICE_NONE (-1)

// The storage device the model's defaults put first of `type`, or -1.
static int first_of_type(const doc_t *d, unsigned type) {
    for (int i = 0; i < d->n_storage; i++)
        if (d->storage[i].type == type)
            return i;
    return DEVICE_NONE;
}

// Point the startup device at the first hard disk, else at nothing.
static void default_startup(const hw_profile_t *p, doc_t *d) {
    int i = first_of_type(d, STORAGE_DEV_HD), unit = 0;
    const storage_bus_decl_t *b = i >= 0 ? machine_storage_bay_find(p, d->storage[i].bay, &unit) : NULL;
    if (b && b->startup_ok) {
        d->startup = (machine_startup_t){.none = false, .type = STORAGE_DEV_HD};
        machine_copy_str(d->startup.bay, sizeof d->startup.bay, d->storage[i].bay);
    } else {
        d->startup = (machine_startup_t){.none = true};
    }
}

// Is the card in this document entry a display device?
static bool doc_card_is_display(const doc_card_t *c) {
    if (c->pci) {
        const pci_card_kind_t *k = pci_card_find(c->card);
        return k && strcmp(pci_class(k), "display") == 0;
    }
    const nubus_card_kind_t *k = nubus_card_find(c->card);
    return k && nubus_kind_monitors(k, c->generic);
}

// The monitors a card offers (catalogue ids).
static int card_monitors(const doc_card_t *c, const char **out, int max) {
    const nubus_monitor_t *t = NULL;
    if (c->pci) {
        t = pci_card_monitors(pci_card_find(c->card));
    } else {
        const nubus_card_kind_t *k = nubus_card_find(c->card);
        t = nubus_kind_monitors(k, c->generic);
    }
    return table_monitors(t, out, max);
}

static void displays_from_cards(const hw_profile_t *p, doc_t *d);

// The model's defaults.
static void doc_defaults(const hw_profile_t *p, doc_t *d) {
    memset(d, 0, sizeof *d);
    // The profile as its options' defaults make it
    hw_profile_t buf;
    p = machine_profile_configure(p, NULL, NULL, &buf);
    d->ram_kb = p->ram_default / 1024u;
    const config_option_decl_t *opts[MACHINE_OPTIONS_MAX];
    int no = scalar_options(p, opts, MACHINE_OPTIONS_MAX);
    for (int i = 0; i < no; i++) {
        machine_copy_str(d->options[i].id, sizeof d->options[i].id, opts[i]->id);
        machine_copy_str(d->options[i].value, sizeof d->options[i].value, opts[i]->default_value);
    }
    d->n_options = no;
    d->n_floppies = profile_floppy_count(p);
    for (int i = 0; i < d->n_floppies && i < DOC_FLOPPIES_MAX; i++)
        machine_copy_str(d->floppy[i], sizeof d->floppy[i], floppy_default_type(&p->floppy_slots[i]));
    for (const storage_device_decl_t *s = p->default_storage; s && s->type && d->n_storage < MACHINE_STORAGE_MAX; s++) {
        const storage_bus_decl_t *b = bus_at(p, s->bus);
        if (!b)
            continue;
        machine_storage_dev_t *e = &d->storage[d->n_storage++];
        machine_storage_bay_path(b, s->unit, e->bay, sizeof e->bay);
        e->type = s->type;
    }
    default_startup(p, d);
    socket_t socks[SOCKETS_MAX];
    int ns = model_sockets(p, socks, SOCKETS_MAX);
    for (int i = 0; i < ns; i++) {
        if (!socks[i].default_card)
            continue;
        // A factory card whose ROM is not offered, and that has no
        // substitute, is not in the default configuration: the socket opens
        // empty (and a stand-in, where the machine has one, shows instead).
        const pci_card_kind_t *pk = socks[i].pci ? pci_card_find(socks[i].default_card) : NULL;
        if (pk && pci_status(pk) == CARD_UNAVAILABLE)
            continue;
        doc_card_t *c = &d->cards[d->n_cards++];
        *c = (doc_card_t){.pci = socks[i].pci, .slot = socks[i].slot};
        machine_copy_str(c->card, sizeof c->card, socks[i].default_card);
        // A display card whose real ROM is not offered: its generic entry
        const nubus_card_kind_t *nk = socks[i].pci ? NULL : nubus_card_find(socks[i].default_card);
        c->generic = nubus_has_generic(nk) && nubus_status(nk) != CARD_OK;
    }
    d->cards_given = true;
    // Displays: one monitor, on the built-in video if there is one, else on
    // the first display card (D6).
    displays_from_cards(p, d);
}

// The document as a value (what catalog.default_config returns).
static value_t doc_value(const hw_profile_t *p, const doc_t *d) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "model", val_str(p->id));
    value_map_builder_t *o = val_map_new();
    char kb[16];
    snprintf(kb, sizeof kb, "%u", d->ram_kb);
    val_map_put(o, "memory", val_str(kb));
    for (int i = 0; i < d->n_options; i++)
        val_map_put(o, d->options[i].id, val_str(d->options[i].value));
    val_map_put(b, "options", val_map_finish(o));
    value_map_builder_t *f = val_map_new();
    for (int i = 0; i < d->n_floppies && i < DOC_FLOPPIES_MAX; i++) {
        char path[MACHINE_STORAGE_BAY_MAX];
        floppy_drive_path(p, i, path, sizeof path);
        val_map_put(f, path, val_str(d->floppy[i]));
    }
    val_map_put(b, "floppies", val_map_finish(f));
    vlist_t st = {0};
    for (int i = 0; i < d->n_storage; i++) {
        value_map_builder_t *e = val_map_new();
        val_map_put(e, "bay", val_str(d->storage[i].bay));
        val_map_put(e, "type", val_str(storage_type_id(d->storage[i].type)));
        if (d->storage[i].model[0])
            val_map_put(e, "model", val_str(d->storage[i].model));
        vl_push(&st, val_map_finish(e));
    }
    val_map_put(b, "storage", vl_finish(&st));
    if (d->startup.none || !d->startup.bay[0]) {
        val_map_put(b, "startup", val_none());
    } else {
        value_map_builder_t *s = val_map_new();
        val_map_put(s, "bay", val_str(d->startup.bay));
        if (d->startup.partition > 0)
            val_map_put(s, "partition", val_int(d->startup.partition));
        val_map_put(b, "startup", val_map_finish(s));
    }
    vlist_t cards = {0};
    for (int i = 0; i < d->n_cards; i++) {
        value_map_builder_t *c = val_map_new();
        char id[16];
        machine_slot_id(d->cards[i].pci, d->cards[i].slot, id, sizeof id);
        val_map_put(c, "slot", val_str(id));
        char card[64];
        snprintf(card, sizeof card, "%s%s", d->cards[i].card, d->cards[i].generic ? GENERIC_SUFFIX : "");
        val_map_put(c, "card", val_str(card));
        value_map_builder_t *co = val_map_new();
        for (int k = 0; k < d->cards[i].n_options; k++)
            val_map_put(co, d->cards[i].options[k].key, val_str(d->cards[i].options[k].value));
        val_map_put(c, "options", val_map_finish(co));
        vl_push(&cards, val_map_finish(c));
    }
    val_map_put(b, "cards", vl_finish(&cards));
    value_map_builder_t *ds = val_map_new();
    for (int i = 0; i < d->n_displays; i++) {
        value_map_builder_t *x = val_map_new();
        val_map_put(x, "monitor", val_str(d->displays[i].monitor));
        if (d->displays[i].mode[0])
            val_map_put(x, "mode", val_str(d->displays[i].mode));
        val_map_put(ds, d->displays[i].device, val_map_finish(x));
    }
    val_map_put(b, "displays", val_map_finish(ds));
    return val_map_finish(b);
}

value_t machine_config_defaults(const hw_profile_t *p) {
    doc_t *d = calloc(1, sizeof *d);
    if (!d)
        return val_err("catalog.default_config: out of memory");
    doc_defaults(p, d);
    value_t v = doc_value(p, d);
    free(d);
    return v;
}

void machine_config_put_tree(const hw_profile_t *p, value_map_builder_t *b) {
    vlist_t opts = {0};
    vl_push(&opts, memory_option_value(p));
    const config_option_decl_t *decl[MACHINE_OPTIONS_MAX];
    int no = scalar_options(p, decl, MACHINE_OPTIONS_MAX);
    for (int i = 0; i < no; i++)
        vl_push(&opts, option_value(decl[i]));
    val_map_put(b, "options", vl_finish(&opts));

    vlist_t flops = {0};
    int i = 0;
    for (const floppy_slot_t *s = p->floppy_slots; s && s->label; s++, i++) {
        value_map_builder_t *fb = val_map_new();
        char path[MACHINE_STORAGE_BAY_MAX];
        floppy_drive_path(p, i, path, sizeof path);
        val_map_put(fb, "path", val_str(path));
        val_map_put(fb, "label", val_str(s->label));
        vlist_t types = {0};
        if (s->optional)
            vl_push(&types, id_label("none", "None", NULL));
        vl_push(&types, id_label(floppy_kind_to_string(s->kind), floppy_type_label(s->kind), NULL));
        val_map_put(fb, "types", vl_finish(&types));
        val_map_put(fb, "default", val_str(floppy_default_type(s)));
        vl_push(&flops, val_map_finish(fb));
    }
    val_map_put(b, "floppies", vl_finish(&flops));

    vlist_t buses = {0};
    for (const storage_bus_decl_t *s = p->storage; s && s->path; s++)
        vl_push(&buses, storage_bus_value(p, s, false));
    // Then the bus each PCI socket's card may bring.
    for (const pci_slot_decl_t *d = p->pci_slots; d && d->slot; d++)
        if (d->kind == PCI_SLOT_SOCKET && card_bus_decl(p, d))
            vl_push(&buses, storage_bus_value(p, card_bus_decl(p, d), true));
    val_map_put(b, "storage", vl_finish(&buses));

    socket_t socks[SOCKETS_MAX];
    int ns = catalog_sockets(p, socks, SOCKETS_MAX);
    val_map_put(b, "slots", slots_value(socks, ns));
    val_map_put(b, "cards", cards_value(p, socks, ns));
    val_map_put(b, "displays", displays_value(p));
    val_map_put(b, "monitors", monitors_value(p, socks, ns));
    val_map_put(b, "defaults", machine_config_defaults(p));
}

// ============================================================================
// Reading a document
// ============================================================================

// Fail with a message naming the node.
static value_t bad(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static value_t bad(const char *fmt, ...) {
    char msg[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    return val_err("machine.boot: %s", msg);
}

// The integer member `key`, accepting a JSON number.
static bool map_int(const value_t *m, const char *key, int64_t *out) {
    const value_t *v = m ? value_map_get(m, key) : NULL;
    if (!v)
        return false;
    if (v->kind == VK_INT)
        return (*out = v->i), true;
    if (v->kind == VK_UINT)
        return (*out = (int64_t)v->u), true;
    return false;
}

// Reject members of `m` outside `allowed` (NULL-terminated).
const char *machine_unknown_key(const value_t *m, const char *const *allowed) {
    for (size_t i = 0; i < m->map.len; i++) {
        const char *k = m->map.entries[i].key;
        bool ok = false;
        for (const char *const *a = allowed; *a; a++)
            ok |= strcmp(*a, k) == 0;
        if (!ok)
            return k;
    }
    return NULL;
}

static value_t check_keys(const value_t *m, const char *node, const char *const *allowed) {
    const char *k = machine_unknown_key(m, allowed);
    return k ? bad("%s: unknown member '%s'", node, k) : val_none();
}

// options: memory and every scalar option (V1).
static value_t read_options(const hw_profile_t *p, const value_t *m, doc_t *d) {
    if (m->kind != VK_MAP)
        return bad("options: expected an object");
    const config_option_decl_t *decl[MACHINE_OPTIONS_MAX];
    int no = scalar_options(p, decl, MACHINE_OPTIONS_MAX);
    for (size_t i = 0; i < m->map.len; i++) {
        const char *k = m->map.entries[i].key;
        const value_t *v = &m->map.entries[i].val;
        char num[24];
        const char *s = v->kind == VK_STRING ? v->s : NULL;
        if (!s && v->kind == VK_INT) {
            snprintf(num, sizeof num, "%lld", (long long)v->i);
            s = num;
        }
        if (!s)
            return bad("options.%s: expected a value id", k);
        if (strcmp(k, "memory") == 0) {
            // Digits only (strtoul would take blanks and a sign), and no
            // value past 32 bits, which would truncate to some other size.
            char *end = NULL;
            unsigned long long kb = (*s >= '0' && *s <= '9') ? strtoull(s, &end, 10) : 0;
            if (!end || *end || kb > UINT32_MAX || !hw_profile_ram_option_allowed(p, (uint32_t)kb))
                return bad("options.memory: \"%s\" is not one of the model's memory sizes", s);
            d->ram_kb = (uint32_t)kb;
            continue;
        }
        int at = -1;
        for (int j = 0; j < no; j++)
            if (strcmp(decl[j]->id, k) == 0)
                at = j;
        if (at < 0)
            return bad("options: model '%s' has no option '%s'", p->id, k);
        // A document asking for the real video ROM while it is not offered
        // boots the generic one, as the card itself always did
        if (strcmp(k, "video_rom") == 0 && strcmp(s, "real") == 0 && !option_has_value(decl[at], s))
            s = "generic";
        if (!option_has_value(decl[at], s))
            return bad("options.%s: \"%s\" is not one of its values", k, s);
        machine_copy_str(d->options[at].value, sizeof d->options[at].value, s);
    }
    return val_none();
}

// The cross-option constraints (V1's `requires`).
static value_t check_requires(const hw_profile_t *p, const doc_t *d) {
    const config_option_decl_t *decl[MACHINE_OPTIONS_MAX];
    int no = scalar_options(p, decl, MACHINE_OPTIONS_MAX);
    for (int i = 0; i < no; i++) {
        const config_option_decl_t *o = decl[i];
        if (!o->requires_value || strcmp(d->options[i].value, o->requires_value) != 0)
            continue;
        for (int j = 0; j < no; j++) {
            if (strcmp(decl[j]->id, o->requires_option) == 0 && strcmp(d->options[j].value, o->requires_not) == 0)
                return bad("options.%s: \"%s\" requires %s \xe2\x89\xa0 %s", o->id, o->requires_value,
                           o->requires_option, o->requires_not);
        }
    }
    return val_none();
}

// The document's value of option `id` (machine_profile_configure).
static const char *doc_option(const void *ctx, const char *id) {
    const doc_t *d = ctx;
    for (int i = 0; i < d->n_options; i++)
        if (strcmp(d->options[i].id, id) == 0)
            return d->options[i].value;
    return NULL;
}

// floppies (V2).
static value_t read_floppies(const hw_profile_t *p, const value_t *m, doc_t *d) {
    if (m->kind != VK_MAP)
        return bad("floppies: expected an object");
    int n = profile_floppy_count(p);
    for (size_t i = 0; i < m->map.len; i++) {
        const char *k = m->map.entries[i].key;
        const value_t *v = &m->map.entries[i].val;
        // A position is named by its drive's canonical path
        int at = -1;
        for (int j = 0; j < n && j < DOC_FLOPPIES_MAX && at < 0; j++) {
            char path[MACHINE_STORAGE_BAY_MAX];
            floppy_drive_path(p, j, path, sizeof path);
            if (strcmp(path, k) == 0)
                at = j;
        }
        if (at < 0)
            return bad("floppies: model '%s' has no floppy drive '%s'", p->id, k);
        if (v->kind != VK_STRING)
            return bad("floppies[\"%s\"]: expected a drive type", k);
        const floppy_slot_t *s = &p->floppy_slots[at];
        bool ok = strcmp(v->s, floppy_kind_to_string(s->kind)) == 0 || (s->optional && strcmp(v->s, "none") == 0);
        if (!ok)
            return bad("floppies[\"%s\"]: \"%s\" is not a drive type this position takes", k, v->s);
        machine_copy_str(d->floppy[at], sizeof d->floppy[at], v->s);
    }
    return val_none();
}

// How many drives the machine is built with: positions hold drives in order.
static value_t floppy_count(const hw_profile_t *p, const doc_t *d, int *out) {
    int n = profile_floppy_count(p), count = 0;
    for (int i = 0; i < n && i < DOC_FLOPPIES_MAX; i++) {
        if (strcmp(d->floppy[i], "none") == 0)
            continue;
        if (count != i) {
            char path[MACHINE_STORAGE_BAY_MAX];
            floppy_drive_path(p, i, path, sizeof path);
            return bad("floppies[\"%s\"]: \"%s\" needs a drive in \"%s\" first", path, p->floppy_slots[i].label,
                       p->floppy_slots[i - 1].label);
        }
        count++;
    }
    *out = count;
    return val_none();
}

// storage (V3): each device a bay, named by its canonical path.
static value_t read_storage(const hw_profile_t *p, const value_t *l, doc_t *d) {
    if (l->kind != VK_LIST)
        return bad("storage: expected a list");
    d->n_storage = 0;
    for (size_t i = 0; i < l->list.len; i++) {
        const value_t *e = &l->list.items[i];
        if (e->kind != VK_MAP)
            return bad("storage[%zu]: expected an object", i);
        static const char *const keys[] = {"bay", "type", "model", NULL};
        value_t err = check_keys(e, "storage[]", keys);
        if (val_is_error(&err))
            return err;
        const char *bay = map_str(e, "bay");
        int unit = 0;
        unsigned type = 0;
        if (!bay || !*bay)
            return bad("storage[%zu]: expected a bay (its path, as catalog.profile lists the units)", i);
        const storage_bus_decl_t *b = machine_storage_bay_find(p, bay, &unit);
        if (!b)
            return bad("storage[%zu]: model '%s' has no bay '%s'", i, p->id, bay);
        if (!storage_type_parse(map_str(e, "type"), &type))
            return bad("storage[%zu]: type must be \"hd\" or \"cd\"", i);
        char pos[64] = "";
        if (unit >= 0 && unit < unit_count(b))
            storage_position(b, unit, pos, sizeof pos);
        if (unit < 0 || unit >= unit_count(b) || !(b->units & (1u << unit)))
            return bad("storage[%zu]: \"%s\" has no unit %d", i, b->label, unit);
        if (b->reserved & (1u << unit))
            return bad("storage[%zu]: unit %d on \"%s\" is reserved", i, unit, b->label);
        if (!(b->accepts & type))
            return bad("storage[%zu]: \"%s\" takes no %s", i, b->label, storage_type_label(type));
        // A SCSI CD-ROM drive may name its model; nothing else has one.
        const char *model = map_str(e, "model");
        if (model && *model) {
            if (type != STORAGE_DEV_CD || b->kind != STORAGE_KIND_SCSI)
                return bad("storage[%zu]: only a CD-ROM drive on a SCSI bus has a model", i);
            if (!scsi_cd_drive_find(model))
                return bad("storage[%zu]: no CD-ROM drive model '%s'", i, model);
        }
        for (int j = 0; j < d->n_storage; j++) {
            int ounit = 0;
            const storage_bus_decl_t *ob = machine_storage_bay_find(p, d->storage[j].bay, &ounit);
            if (!ob || ounit != unit)
                continue;
            bool same = ob == b;
            bool shared = (b->shares_units_with && strcmp(b->shares_units_with, ob->path) == 0) ||
                          (ob->shares_units_with && strcmp(ob->shares_units_with, b->path) == 0);
            if (same)
                return bad("storage[%zu]: %s on \"%s\" is already used", i, pos, b->label);
            if (shared)
                return bad("storage[%zu]: %s on \"%s\" is already used on \"%s\" (shared ID space)", i, pos, b->label,
                           ob->label);
        }
        if (d->n_storage >= MACHINE_STORAGE_MAX)
            return bad("storage: too many devices");
        machine_storage_dev_t *o = &d->storage[d->n_storage++];
        machine_storage_bay_path(b, unit, o->bay, sizeof o->bay); // canonical spelling
        o->type = type;
        machine_copy_str(o->model, sizeof o->model, model ? model : "");
    }
    return val_none();
}

// The positions a model has, capped at the two a controller drives.
static int n_floppies_max(const hw_profile_t *p) {
    int n = profile_floppy_count(p);
    return n > DOC_FLOPPIES_MAX ? DOC_FLOPPIES_MAX : n;
}

// The headless drive= shorthand, "bay:type[;...]" (the bay by its path), appended to
// storage; a CD-ROM drive's type may name its model, "cd@applecd600i".
// Checked as the document's own entries are.
static value_t add_drives(const hw_profile_t *p, const char *spec, doc_t *d) {
    value_t *items = NULL;
    size_t n = 0, cap = 0;
    // Keep what storage already has, then add.
    for (int i = 0; i < d->n_storage; i++) {
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "bay", val_str(d->storage[i].bay));
        val_map_put(b, "type", val_str(storage_type_id(d->storage[i].type)));
        if (d->storage[i].model[0])
            val_map_put(b, "model", val_str(d->storage[i].model));
        val_list_push(&items, &n, &cap, val_map_finish(b));
    }
    char buf[1024];
    if (!machine_copy_str(buf, sizeof buf, spec)) {
        value_t l = val_list(items, n);
        value_free(&l);
        return bad("drive=: too long");
    }
    value_t err = val_none();
    char *save = NULL;
    for (char *e = strtok_r(buf, ";", &save); e; e = strtok_r(NULL, ";", &save)) {
        char *bay = e, *type = strchr(e, ':');
        if (!type || strchr(type + 1, ':')) {
            err = bad("drive=%s: expected bay:type (the bay by its path, as catalog.profile lists the units)", e);
            break;
        }
        *type++ = '\0';
        char *model = strchr(type, '@'); // "cd@applecd600i": a CD-ROM drive's model
        if (model)
            *model++ = '\0';
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "bay", val_str(bay));
        val_map_put(b, "type", val_str(type));
        if (model)
            val_map_put(b, "model", val_str(model));
        val_list_push(&items, &n, &cap, val_map_finish(b));
    }
    value_t l = val_list(items, n);
    if (!val_is_error(&err)) {
        err = read_storage(p, &l, d);
        if (!val_is_error(&err))
            default_startup(p, d);
    }
    value_free(&l);
    return err;
}

// Can any of the model's buses hold the startup device?
static bool has_startup_bus(const hw_profile_t *p) {
    for (const storage_bus_decl_t *b = p->storage; b && b->path; b++)
        if (b->startup_ok)
            return true;
    return false;
}

// startup (V9): the bay of a device in storage.  A model with no
// startup-device record at all (the Plus, whose ROM boots the highest SCSI
// ID) ignores the member: a document saved before it lost the setting, or a
// link, may still name a device.
static value_t read_startup(const hw_profile_t *p, const value_t *v, doc_t *d) {
    if (v->kind == VK_NONE || !has_startup_bus(p)) {
        d->startup = (machine_startup_t){.none = true};
        return val_none();
    }
    if (v->kind != VK_MAP)
        return bad("startup: expected {bay} or null");
    static const char *const keys[] = {"bay", "partition", NULL};
    value_t err = check_keys(v, "startup", keys);
    if (val_is_error(&err))
        return err;
    const char *bay = map_str(v, "bay");
    if (!bay || !*bay)
        return bad("startup: expected {bay} or null");
    // The partition: a partition map entry's number (1-based), when given.
    int64_t partition = 0;
    if (value_map_get(v, "partition") && (!map_int(v, "partition", &partition) || partition < 1 || partition > 255))
        return bad("startup: partition must be a partition number, 1 to 255");
    int unit = 0;
    const storage_bus_decl_t *b = machine_storage_bay_find(p, bay, &unit);
    char canon[MACHINE_STORAGE_BAY_MAX] = "";
    if (b)
        machine_storage_bay_path(b, unit, canon, sizeof canon);
    for (int i = 0; b && i < d->n_storage; i++) {
        if (strcmp(d->storage[i].bay, canon) != 0)
            continue;
        if (!b->startup_ok) {
            char pos[64];
            storage_position(b, unit, pos, sizeof pos);
            return bad("startup: %s on \"%s\" \xe2\x80\x94 this machine's startup record cannot name that bus", pos,
                       b->label);
        }
        d->startup = (machine_startup_t){.none = false, .type = d->storage[i].type, .partition = (int)partition};
        machine_copy_str(d->startup.bay, sizeof d->startup.bay, canon);
        return val_none();
    }
    return bad("startup: no device in bay %s in storage", bay);
}

// cards (V4, V5 in part -- the bus checks the rest).
static value_t read_cards(const hw_profile_t *p, const value_t *l, doc_t *d) {
    if (l->kind != VK_LIST)
        return bad("cards: expected a list");
    d->n_cards = 0;
    d->cards_given = true;
    socket_t socks[SOCKETS_MAX];
    int ns = model_sockets(p, socks, SOCKETS_MAX);
    for (size_t i = 0; i < l->list.len; i++) {
        const value_t *e = &l->list.items[i];
        if (e->kind != VK_MAP)
            return bad("cards[%zu]: expected an object", i);
        static const char *const keys[] = {"slot", "card", "options", NULL};
        value_t err = check_keys(e, "cards[]", keys);
        if (val_is_error(&err))
            return err;
        const char *slot = map_str(e, "slot"), *card = map_str(e, "card");
        int at = -1;
        for (int s = 0; s < ns; s++)
            if (slot && strcmp(socks[s].id, slot) == 0)
                at = s;
        if (at < 0)
            return bad("cards[%zu]: model '%s' has no slot '%s'", i, p->id, slot ? slot : "");
        if (!card || !*card)
            return bad("cards[%zu]: card is required", i);
        for (int j = 0; j < d->n_cards; j++)
            if (d->cards[j].slot == socks[at].slot && d->cards[j].pci == socks[at].pci)
                return bad("cards[%zu]: \"%s\" is already occupied", i, socks[at].label);
        // The card: one of either bus's registry, fitting this slot.
        const char *card_label = NULL;
        const char *kind_id = card; // the registry id (a generic variant's card)
        bool fits = false, generic = false;
        const pci_card_kind_t *pk = NULL;
        if (socks[at].pci) {
            pk = pci_card_find(card);
            const pci_slot_decl_t *sd = NULL;
            for (const pci_slot_decl_t *x = p->pci_slots; x && x->slot; x++)
                if (x->slot == socks[at].slot)
                    sd = x;
            if (pk) {
                card_label = pk->display_name;
                fits = sd && pci_card_fits_socket(sd, pk);
            }
        } else {
            const nubus_card_kind_t *nk = nubus_card_find(card);
            if (!nk && (nk = nubus_generic_base(card)) != NULL)
                generic = true; // the card on its generated ROM
            else if (nubus_has_generic(nk) && nubus_status(nk) != CARD_OK)
                generic = true; // its real ROM is not offered: the generic one, as always
            const nubus_slot_decl_t *sd = NULL;
            for (const nubus_slot_decl_t *x = p->nubus_slots; x && x->slot; x++)
                if (x->slot == socks[at].slot)
                    sd = x;
            if (nk) {
                card_label = nk->display_name;
                kind_id = nk->id;
                fits = sd && nubus_card_fits_socket(sd, nk);
            }
        }
        if (!card_label) {
            // A card of the other bus, or none at all.
            const nubus_card_kind_t *other_n = socks[at].pci ? nubus_card_find(card) : NULL;
            const pci_card_kind_t *other_p = socks[at].pci ? NULL : pci_card_find(card);
            if (other_n || other_p)
                return bad("cards[%zu]: \"%s\" does not fit \"%s\"", i,
                           other_n ? other_n->display_name : other_p->display_name, socks[at].label);
            return bad("cards[%zu]: no card '%s'", i, card);
        }
        if (!fits)
            return bad("cards[%zu]: \"%s\" does not fit \"%s\"", i, card_label, socks[at].label);
        doc_card_t *c = &d->cards[d->n_cards++];
        *c = (doc_card_t){.pci = socks[at].pci, .slot = socks[at].slot, .generic = generic};
        if (!machine_copy_str(c->card, sizeof c->card, kind_id))
            return bad("cards[%zu]: card id '%s' is too long", i, card);
        const value_t *opts = value_map_get(e, "options");
        if (opts && opts->kind != VK_NONE) {
            if (opts->kind != VK_MAP)
                return bad("cards[%zu].options: expected an object", i);
            for (size_t k = 0; k < opts->map.len; k++) {
                const value_t *ov = &opts->map.entries[k].val;
                if (ov->kind != VK_STRING)
                    return bad("cards[%zu].options.%s: expected a value id", i, opts->map.entries[k].key);
                if (c->n_options >= SLOT_OPTIONS_MAX)
                    return bad("cards[%zu].options: too many", i);
                // The slots= grammar the cards are checked through reserves
                // three keys and three separators: a card option may use none
                // of them (the generic ROM is the `_generic` card id, the
                // mode is displays.*.mode).
                const char *key = opts->map.entries[k].key;
                if (strcmp(key, "mode") == 0 || strcmp(key, "custom") == 0 || strcmp(key, "rom") == 0)
                    return bad("cards[%zu].options: \"%s\" is not a card option", i, key);
                if (strpbrk(key, ",;=") || strpbrk(ov->s, ",;="))
                    return bad("cards[%zu].options.%s: a key or value cannot contain ',', ';' or '='", i, key);
                // A declared option takes one of its declared values (V5);
                // an undeclared one is the card's own to accept or refuse.
                const pci_card_option_t *decl = NULL;
                for (const pci_card_option_t *o = pk ? pk->options : NULL; o && o->key; o++)
                    if (strcmp(o->key, opts->map.entries[k].key) == 0)
                        decl = o;
                if (decl) {
                    bool known = false;
                    for (const char *const *v = decl->values; v && *v; v++)
                        known |= strcmp(*v, ov->s) == 0;
                    if (!known)
                        return bad("cards[%zu].options.%s: \"%s\" is not one of the card's values", i, decl->key,
                                   ov->s);
                }
                slot_option_t *so = &c->options[c->n_options++];
                if (!machine_copy_str(so->key, sizeof so->key, opts->map.entries[k].key) ||
                    !machine_copy_str(so->value, sizeof so->value, ov->s))
                    return bad("cards[%zu].options: %s is too long", i, opts->map.entries[k].key);
            }
        }
    }
    // A slot that is occupied cannot be used while another occupied slot
    // excludes it.
    for (int a = 0; a < d->n_cards; a++) {
        for (int s = 0; s < ns; s++) {
            if (socks[s].pci != d->cards[a].pci || socks[s].slot != d->cards[a].slot || !socks[s].excludes)
                continue;
            for (int b2 = 0; b2 < d->n_cards; b2++) {
                if (!d->cards[b2].pci && d->cards[b2].slot == socks[s].excludes) {
                    const char *other = "";
                    for (int t = 0; t < ns; t++)
                        if (!socks[t].pci && socks[t].slot == socks[s].excludes)
                            other = socks[t].label;
                    return bad("cards: \"%s\" cannot be used while \"%s\" is occupied", socks[s].label, other);
                }
            }
        }
    }
    return val_none();
}

// displays (V7, the device/monitor half; modes are checked by the bus).
static value_t read_displays(const hw_profile_t *p, const value_t *m, doc_t *d) {
    if (m->kind != VK_MAP)
        return bad("displays: expected an object");
    // Which members were given, and whether any of them is connected: an
    // absent member then takes "none" (one monitor, D6), otherwise its default.
    bool any_connected = false;
    for (size_t i = 0; i < m->map.len; i++) {
        const value_t *x = &m->map.entries[i].val;
        if (x->kind != VK_MAP)
            return bad("displays.%s: expected an object", m->map.entries[i].key);
        const char *mon = map_str(x, "monitor");
        if (mon && strcmp(mon, MONITOR_NONE) != 0)
            any_connected = true;
    }
    for (size_t i = 0; i < m->map.len; i++) {
        const char *dev = m->map.entries[i].key;
        bool known = false;
        for (int j = 0; j < d->n_displays; j++)
            known |= strcmp(d->displays[j].device, dev) == 0;
        if (!known)
            return bad("displays: \"%s\" is not a display device of this configuration "
                       "(built-in video, or a slot holding a display card)",
                       dev);
    }
    for (int j = 0; j < d->n_displays; j++) {
        doc_display_t *x = &d->displays[j];
        const value_t *given = value_map_get(m, x->device);
        if (!given) {
            if (any_connected)
                machine_copy_str(x->monitor, sizeof x->monitor, MONITOR_NONE);
            continue;
        }
        static const char *const keys[] = {"monitor", "mode", NULL};
        value_t err = check_keys(given, "displays.*", keys);
        if (val_is_error(&err))
            return err;
        const char *mon = map_str(given, "monitor");
        const char *mode = map_str(given, "mode");
        if (mon) {
            // The monitor must be one this device takes.
            bool ok = strcmp(mon, MONITOR_NONE) == 0;
            const char *mons[MONITORS_MAX];
            int nm = 0;
            if (strcmp(x->device, "builtin") == 0) {
                nm = builtin_monitors(p, mons, MONITORS_MAX);
            } else {
                for (int c = 0; c < d->n_cards; c++) {
                    char id[16];
                    machine_slot_id(d->cards[c].pci, d->cards[c].slot, id, sizeof id);
                    if (strcmp(id, x->device) == 0)
                        nm = card_monitors(&d->cards[c], mons, MONITORS_MAX);
                }
            }
            for (int k = 0; k < nm; k++)
                ok |= strcmp(mons[k], mon) == 0;
            if (!ok)
                return bad("displays.%s: monitor \"%s\" is not one this device takes", x->device, mon);
            machine_copy_str(x->monitor, sizeof x->monitor, mon);
        }
        if (mode && !machine_copy_str(x->mode, sizeof x->mode, mode))
            return bad("displays.%s: mode \"%s\" is too long", x->device, mode);
    }
    return val_none();
}

// Rebuild the display list from the cards (after `cards` was read): built-in
// video, then each display card, with the default connection rule.
static void displays_from_cards(const hw_profile_t *p, doc_t *d) {
    d->n_displays = 0;
    bool connected = false;
    if (p->builtin_video && builtin_default_monitor(p)) {
        doc_display_t *x = &d->displays[d->n_displays++];
        *x = (doc_display_t){0};
        machine_copy_str(x->device, sizeof x->device, "builtin");
        machine_copy_str(x->monitor, sizeof x->monitor, builtin_default_monitor(p));
        connected = true;
    }
    for (int i = 0; i < d->n_cards; i++) {
        if (!doc_card_is_display(&d->cards[i]))
            continue;
        doc_display_t *x = &d->displays[d->n_displays++];
        *x = (doc_display_t){0};
        machine_slot_id(d->cards[i].pci, d->cards[i].slot, x->device, sizeof x->device);
        const char *mons[MONITORS_MAX];
        int nm = card_monitors(&d->cards[i], mons, MONITORS_MAX);
        machine_copy_str(x->monitor, sizeof x->monitor, (!connected && nm) ? mons[0] : MONITOR_NONE);
        connected |= nm > 0;
    }
}

// ============================================================================
// Into construction arguments
// ============================================================================

// The NuBus card row a display's monitor and mode select, and the depth.
static const nubus_monitor_t *nubus_row(const nubus_monitor_t *t, const char *monitor, const char *mode, int *depth) {
    unsigned w = 0, h = 0;
    int dd = 0;
    bool want_mode = mode && *mode;
    if (want_mode && sscanf(mode, "%ux%ux%d", &w, &h, &dd) != 3)
        return NULL;
    for (const nubus_monitor_t *m = t; m && m->id; m++) {
        if (!m->monitor || strcmp(m->monitor, monitor) != 0)
            continue;
        if (!want_mode) {
            *depth = 0;
            return m;
        }
        if (m->width != w || m->height != h)
            continue;
        for (const int *x = m->depths; x && *x; x++) {
            if (*x == dd) {
                *depth = dd;
                return m;
            }
        }
    }
    return NULL;
}

// Write `doc_card`'s slots= entry (for machine_slots_resolve, which checks
// card fit, options, mode and ROM once for every way a card is named).
static value_t card_slot_spec(const doc_card_t *c, const doc_display_t *disp, char *buf, size_t len) {
    // (A card whose declaration ROM is not offered boots its substitute ROM;
    // the resolver decides that as it settles the seats, machine_slots.c.)
    const char *card = c->card;
    // Each append checks the room left, so the next never gets a wrapped size
    size_t n = 0;
#define SPEC_APPEND(...)                                                                                               \
    do {                                                                                                               \
        int w_ = snprintf(buf + n, len - n, __VA_ARGS__);                                                              \
        if (w_ < 0 || (size_t)w_ >= len - n)                                                                           \
            return bad("cards: the configuration is too long");                                                        \
        n += (size_t)w_;                                                                                               \
    } while (0)
    SPEC_APPEND("%d=%s", c->slot, card);
    if (c->generic)
        SPEC_APPEND(",rom=substitute"); // the generic variant
    for (int i = 0; i < c->n_options; i++)
        SPEC_APPEND(",%s=%s", c->options[i].key, c->options[i].value);
    if (disp && disp->mode[0]) {
        if (c->pci)
            return bad("displays: a PCI display card takes no startup mode yet");
        int depth = 0;
        const nubus_card_kind_t *k = nubus_card_find(card);
        const nubus_monitor_t *row = nubus_row(nubus_kind_monitors(k, c->generic), disp->monitor, disp->mode, &depth);
        if (!row)
            return bad("displays.%s: mode \"%s\" is not one of %s's modes on that monitor", disp->device, disp->mode,
                       k ? k->display_name : card);
        SPEC_APPEND(",mode=%s_%dbpp", row->id, depth);
    }
#undef SPEC_APPEND
    return val_none();
}

// The display entry of device `id`, or NULL.
static const doc_display_t *find_display(const doc_t *d, const char *id) {
    for (int i = 0; i < d->n_displays; i++)
        if (strcmp(d->displays[i].device, id) == 0)
            return &d->displays[i];
    return NULL;
}

// The code the built-in port's sense lines read with catalogue monitor `mon`
// plugged in: its row's (a port whose monitors are a card kind's rows), else
// the family's resolver's; MACHINE_SENSE_NONE with none.  A port without
// sense lines has no resolver, and nothing reads its code.
static uint8_t builtin_sense(const hw_profile_t *p, const char *mon) {
    const builtin_video_desc_t *bv = p->builtin_video;
    if (!bv || strcmp(mon, MONITOR_NONE) == 0)
        return MACHINE_SENSE_NONE;
    if (bv->slot_monitors) {
        const nubus_monitor_t *m = builtin_row(p, mon);
        return m ? m->sense_code : MACHINE_SENSE_NONE;
    }
    const char *id = NULL, *cat = NULL;
    for (size_t i = 0; bv->monitor_at && bv->monitor_at(i, &id, &cat); i++) {
        uint8_t s = 0;
        if (strcmp(cat, mon) == 0 && bv->monitor_sense && bv->monitor_sense(id, &s))
            return s;
    }
    return MACHINE_SENSE_NONE;
}

// The built-in port's monitor row (NULL: none plugged in), where the port's
// monitors are a card kind's rows; the build hands it to that device's slot
// entry (the description's builtin_monitor).
static void builtin_set_monitor(const hw_profile_t *p, const nubus_monitor_t *row, machine_slots_t *out) {
    out->builtin_monitor[0] = '\0';
    if (builtin_rows(p))
        machine_copy_str(out->builtin_monitor, sizeof out->builtin_monitor, row ? row->id : MONITOR_NONE);
}

// The built-in port's startup mode: the slot whose PRAM record keeps it
// (0: none chosen) and the record.
typedef struct {
    int slot;
    uint8_t record[8];
} builtin_startup_rec_t;

// Apply the displays to the resolved slot entries: each card's monitor row and
// sense, the built-in port's, and which device is connected.  Every display
// device gets a definite monitor -- "none" where the document plugs none in.
static value_t apply_displays(const hw_profile_t *p, const doc_t *d, machine_slots_t *out,
                              builtin_startup_rec_t *startup) {
    int connected = 0;
    out->builtin_connected = false;
    out->builtin_sense = MACHINE_SENSE_NONE;
    out->builtin_monitor[0] = '\0';
    for (int i = 0; i < d->n_displays; i++) {
        const doc_display_t *x = &d->displays[i];
        bool on = strcmp(x->monitor, MONITOR_NONE) != 0;
        connected += on;
        if (strcmp(x->device, "builtin") == 0) {
            out->builtin_connected = on;
            out->builtin_sense = builtin_sense(p, x->monitor);
            builtin_set_monitor(p, builtin_row(p, x->monitor), out);
            if (x->mode[0]) {
                // The startup mode: the record the port's ROM keeps for it.
                const builtin_startup_t *r = on ? builtin_startup_row(p, x->monitor) : NULL;
                unsigned w = 0, h = 0;
                int dd = 0;
                const builtin_startup_mode_t *m = NULL;
                if (r && sscanf(x->mode, "%ux%ux%d", &w, &h, &dd) == 3 && w == r->width && h == r->height)
                    for (m = r->modes; m->depth && m->depth != dd; m++)
                        ;
                if (!m || !m->depth)
                    return bad("displays.builtin: mode \"%s\" is not one of the built-in video's modes on that monitor",
                               x->mode);
                startup->slot = p->builtin_video->startup_slot;
                memcpy(startup->record, r->record, sizeof r->record);
                startup->record[2] = m->saved_mode;
            }
            continue;
        }
        bool pci = false;
        int slot = 0;
        if (!slot_id_parse(p, x->device, &pci, &slot))
            continue;
        // The slot's entry: the one the cards made, or a new one for a socket
        // that seats its default card (a document with no `cards`).
        slot_opts_t *e = machine_slots_get_or_add(out, slot);
        if (!e)
            continue;
        e->connected = on;
        const char *card = e->card;
        if (!card[0] && pci) {
            for (const pci_slot_decl_t *dc = p->pci_slots; dc && dc->slot; dc++)
                if (dc->slot == slot)
                    card = dc->default_card ? dc->default_card : "";
        } else if (!card[0]) {
            for (const nubus_slot_decl_t *dc = p->nubus_slots; dc && dc->slot; dc++)
                if (dc->slot == slot)
                    card = dc->kind == NUBUS_SLOT_SOCKET ? (dc->default_card ? dc->default_card : "")
                                                         : (dc->builtin_card_id ? dc->builtin_card_id : "");
        }
        // The card's row for the monitor (and the mode, on a NuBus card), the
        // one channel a monitor reaches a card through on either bus.
        const nubus_monitor_t *t =
            pci ? pci_card_monitors(pci_card_find(card)) : nubus_kind_monitors(nubus_card_find(card), e->substitute);
        int depth = 0;
        const nubus_monitor_t *row = on ? nubus_row(t, x->monitor, x->mode[0] ? x->mode : NULL, &depth) : NULL;
        card_entry_set_monitor(e, row);
    }
    if (connected > 1)
        return bad("displays: %d monitors connected; this build supports 1", connected);
    return val_none();
}

// video_sense= is a debug override of the connected device's sense code: a
// card's connector (whose monitor row stays, so its geometry does), or the
// built-in port, which on a Quadra's DAFB also takes Apple's indexed codes
// 8..14.  A PCI card senses the monitor its entry names instead.
static value_t override_sense(const hw_profile_t *p, int sense, machine_slots_t *out) {
    for (int i = 0; i < out->n_slots; i++) {
        slot_opts_t *e = &out->slots[i];
        if (!e->connected)
            continue;
        if (p->pci_slots)
            return bad("video_sense=: the connected display is a PCI card, which senses its configured monitor");
        if (sense > MACHINE_SENSE_NONE)
            return bad("video_sense=%d: a card's connector reads a code 0..7", sense);
        const nubus_slot_decl_t *d = NULL;
        for (const nubus_slot_decl_t *x = p->nubus_slots; x && x->slot; x++)
            if (x->slot == e->slot)
                d = x;
        const char *card = e->card[0] ? e->card : d ? d->default_card : NULL;
        nubus_entry_default_monitor(card ? nubus_card_find(card) : NULL, e);
        e->sense = (uint8_t)sense;
        return val_none();
    }
    if (!out->builtin_connected)
        return bad("video_sense=: no display device is connected");
    if (sense > MACHINE_SENSE_NONE && !p->builtin_video->indexed_sense)
        return bad("video_sense=%d: model '%s''s built-in video reads a code 0..7", sense, p->id);
    out->builtin_sense = (uint8_t)sense;
    return val_none();
}

// The legacy arguments' connection rule: built-in video unless its monitor
// was unplugged, else the first display card seated (lowest slot).
static void legacy_displays(const hw_profile_t *p, const boot_config_t *legacy, machine_slots_t *out) {
    bool builtin_on = p->builtin_video && !(legacy->monitor && strcmp(legacy->monitor, MONITOR_NONE) == 0);
    out->builtin_connected = builtin_on;
    if (builtin_on)
        return;
    // The first display card, in slot order, as the bus will seat it.
    int best = -1;
    for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot; d++) {
        if (d->kind != NUBUS_SLOT_SOCKET && d->kind != NUBUS_SLOT_BUILTIN)
            continue;
        const slot_opts_t *e = machine_slots_find(out, d->slot);
        if (e && e->empty)
            continue;
        const char *card = (e && e->card[0])              ? e->card
                           : d->kind == NUBUS_SLOT_SOCKET ? d->default_card
                                                          : d->builtin_card_id;
        const nubus_card_kind_t *k = card ? nubus_card_find(card) : NULL;
        if (k && k->monitors && (best < 0 || d->slot < best))
            best = d->slot;
    }
    for (const pci_slot_decl_t *d = p->pci_slots; best < 0 && d && d->slot; d++) {
        if (d->kind != PCI_SLOT_SOCKET)
            continue;
        const slot_opts_t *e = machine_slots_find(out, d->slot);
        const char *card = (e && e->card[0]) ? e->card : d->default_card;
        const pci_card_kind_t *k = card ? pci_card_find(card) : NULL;
        if (k && strcmp(pci_class(k), "display") == 0)
            best = d->slot;
    }
    if (best >= 0) {
        slot_opts_t *e = machine_slots_get_or_add(out, best);
        if (e)
            e->connected = true;
    }
}

// nvram: Open Firmware variables by name, set as setenv sets them (V10).
// Each is set here on the board's factory store, so a name the firmware
// does not have, a value it cannot take, or a set the 2 KB partition cannot
// hold is refused before anything is built; the seeding step writes them.
static value_t read_nvram(const hw_profile_t *p, const value_t *m, desc_node_t *root) {
    if (m->kind != VK_MAP)
        return bad("nvram: expected an object of Open Firmware variables");
    if (!p->of_nvram_check)
        return bad("nvram: model '%s' has no Open Firmware NVRAM a configuration can set", p->id);
    char *packed = malloc(MACHINE_OF_VARS_BYTES);
    if (!packed)
        return bad("out of memory");
    size_t at = 0;
    int n = 0;
    value_map_builder_t *vars = val_map_new();
    value_t err = val_none();
    for (size_t i = 0; i < m->map.len && !val_is_error(&err); i++) {
        const char *k = m->map.entries[i].key;
        const value_t *v = &m->map.entries[i].val;
        const char *text = v->kind == VK_STRING ? v->s : v->kind == VK_BOOL ? (v->b ? "true" : "false") : NULL;
        size_t lk = strlen(k) + 1, lv = text ? strlen(text) + 1 : 0;
        if (!text)
            err = bad("nvram.%s: expected a string (or true / false)", k);
        else if (at + lk + lv > MACHINE_OF_VARS_BYTES)
            err = bad("nvram: the variables take more than %d bytes", MACHINE_OF_VARS_BYTES);
        if (val_is_error(&err))
            break;
        memcpy(packed + at, k, lk);
        memcpy(packed + at + lk, text, lv);
        at += lk + lv;
        n++;
        val_map_put(vars, k, val_str(text));
    }
    const char *name = "";
    const char *why = val_is_error(&err) ? NULL : p->of_nvram_check(n, packed, &name);
    if (why) // `name` points into the packed variables
        err = bad("nvram.%s: %s", name, why);
    free(packed);
    value_t list = val_map_finish(vars);
    if (val_is_error(&err)) {
        value_free(&list);
        return err;
    }
    desc_set(root, "nvram", list);
    return val_none();
}

// The description's root and bays from what the document resolved to.
static value_t write_description(const hw_profile_t *p, const doc_t *d, int n_floppies, const machine_slots_t *st,
                                 const builtin_startup_rec_t *startup, machine_desc_t *out) {
    desc_node_t *root = desc_root(out);
    desc_set(root, "model", val_str(p->id));
    desc_set(root, "ram_kb", val_int(d->ram_kb));
    desc_set(root, "floppies", val_int(n_floppies));
    value_map_builder_t *ob = val_map_new();
    for (int i = 0; i < d->n_options; i++)
        val_map_put(ob, d->options[i].id, val_str(d->options[i].value));
    desc_set(root, "options", val_map_finish(ob));
    desc_set(root, "startup", machine_startup_value(&d->startup));
    desc_set(root, "builtin_sense", val_int(st->builtin_sense));
    desc_set(root, "builtin_monitor", val_str(st->builtin_monitor));
    desc_set(root, "builtin_connected", val_bool(st->builtin_connected));
    if (startup->slot) {
        char hex[17];
        for (int i = 0; i < 8; i++)
            snprintf(hex + 2 * i, 3, "%02x", startup->record[i]);
        value_map_builder_t *sb = val_map_new();
        val_map_put(sb, "slot", val_int(startup->slot));
        val_map_put(sb, "record", val_str(hex));
        desc_set(root, "builtin_startup", val_map_finish(sb));
    }
    // Each slot's definite seat, and the ROM its card runs by content
    value_t *items = st->n_slots ? calloc((size_t)st->n_slots, sizeof *items) : NULL;
    if (st->n_slots && !items)
        return bad("out of memory");
    for (int i = 0; i < st->n_slots; i++)
        items[i] = machine_slot_seat_value(&st->slots[i], &st->slot_rom[st->slots[i].slot]);
    desc_set(root, "slots", val_list(items, (size_t)st->n_slots));
    // Each bay, at its canonical path
    for (int i = 0; i < d->n_storage; i++) {
        char label[64], position[112];
        bay_label_on(p, d->storage[i].bay, label, sizeof label, position, sizeof position);
        if (!machine_desc_add_bay(out, &d->storage[i], label))
            return bad("storage: \"%s\" cannot be described", d->storage[i].bay);
    }
    return val_none();
}

value_t machine_config_resolve(const hw_profile_t *p, const value_t *config, const boot_config_t *legacy,
                               machine_desc_t *desc, machine_resources_t *res) {
    doc_t *d = calloc(1, sizeof *d);
    machine_slots_t *out = calloc(1, sizeof *out);
    if (!d || !out) {
        free(d);
        free(out);
        return bad("out of memory");
    }
    machine_slots_init(out);
    builtin_startup_rec_t startup = {0};
    value_t err = val_none();
    doc_defaults(p, d);
    bool have = config && config->kind == VK_MAP;
    const value_t *v_opts = have ? value_map_get(config, "options") : NULL;
    const value_t *v_flop = have ? value_map_get(config, "floppies") : NULL;
    const value_t *v_stor = have ? value_map_get(config, "storage") : NULL;
    const value_t *v_start = have ? value_map_get(config, "startup") : NULL;
    const value_t *v_cards = have ? value_map_get(config, "cards") : NULL;
    const value_t *v_disp = have ? value_map_get(config, "displays") : NULL;
    const value_t *v_nvram = have ? value_map_get(config, "nvram") : NULL;
    bool legacy_cards = (legacy->video_card && *legacy->video_card) || (legacy->pci_card && *legacy->pci_card) ||
                        (legacy->pci_option && *legacy->pci_option) || (legacy->slots && *legacy->slots) ||
                        (legacy->video_mode && *legacy->video_mode) || (legacy->custom_mode && *legacy->custom_mode);
    bool legacy_monitor = legacy->monitor && *legacy->monitor;

    // V8: a legacy argument and the document node it rewrites into.
    if (v_opts && legacy->ram_kb && v_opts->kind == VK_MAP && value_map_get(v_opts, "memory")) {
        err = bad("ram= and config's options.memory both set the memory");
        goto done;
    }
    if (v_cards && legacy_cards) {
        err = bad("config's cards and the legacy card arguments (video_card= / pci_card= / slots= / video_mode= …) "
                  "cannot be mixed");
        goto done;
    }
    if (v_disp && (legacy_monitor || legacy_cards)) {
        err = bad("config's displays and the legacy card or display arguments (monitor= / video_card= / pci_card= / "
                  "slots= / video_mode= …) cannot be mixed");
        goto done;
    }

    // Memory and the scalar options (V1).
    if (legacy->ram_kb) {
        if (!hw_profile_ram_option_allowed(p, legacy->ram_kb)) {
            err = bad("ram %u KB is not one of the model's memory sizes (see catalog.profile(\"%s\").options)",
                      legacy->ram_kb, p->id);
            goto done;
        }
        d->ram_kb = legacy->ram_kb;
    }
    if (v_opts && (err = read_options(p, v_opts, d), val_is_error(&err)))
        goto done;
    if ((err = check_requires(p, d), val_is_error(&err)))
        goto done;
    // From here on the profile is the one the options make: a value that
    // brings hardware (the 660AV's NuBus adapter) brings its slots
    hw_profile_t configured;
    p = machine_profile_configure(p, doc_option, d, &configured);
    // Floppies (V2).
    if (v_flop && (err = read_floppies(p, v_flop, d), val_is_error(&err)))
        goto done;
    int n_floppies = 0;
    // The headless shorthand for "a drive in that position too".
    for (int i = 0; i < legacy->floppies_wanted && i < n_floppies_max(p); i++) {
        if (strcmp(d->floppy[i], "none") == 0)
            machine_copy_str(d->floppy[i], sizeof d->floppy[i], floppy_kind_to_string(p->floppy_slots[i].kind));
    }
    if ((err = floppy_count(p, d, &n_floppies), val_is_error(&err)))
        goto done;
    // Storage (V3) and the startup device (V9).
    if (v_stor) {
        if ((err = read_storage(p, v_stor, d), val_is_error(&err)))
            goto done;
        default_startup(p, d);
    }
    if (legacy->drives && *legacy->drives && (err = add_drives(p, legacy->drives, d), val_is_error(&err)))
        goto done;
    if (v_start && (err = read_startup(p, v_start, d), val_is_error(&err)))
        goto done;

    // Cards: the document's, rewritten into slots= so one validator checks
    // card fit, options, mode and ROM however a card was named (V4-V6).
    boot_config_t slots_doc = *legacy;
    char *spec = NULL;
    if (v_cards) {
        if ((err = read_cards(p, v_cards, d), val_is_error(&err)))
            goto done;
        displays_from_cards(p, d);
    }
    if (v_disp && (err = read_displays(p, v_disp, d), val_is_error(&err)))
        goto done;
    if (have && (v_cards || v_disp)) {
        socket_t socks[SOCKETS_MAX];
        int ns = model_sockets(p, socks, SOCKETS_MAX);
        size_t cap = 4096;
        spec = calloc(1, cap);
        if (!spec) {
            err = bad("out of memory");
            goto done;
        }
        size_t at = 0;
        for (int s = 0; s < ns; s++) {
            const doc_card_t *c = NULL;
            for (int i = 0; i < d->n_cards; i++)
                if (d->cards[i].slot == socks[s].slot && d->cards[i].pci == socks[s].pci)
                    c = &d->cards[i];
            char one[512];
            if (c) {
                char id[16];
                machine_slot_id(c->pci, c->slot, id, sizeof id);
                if ((err = card_slot_spec(c, find_display(d, id), one, sizeof one), val_is_error(&err)))
                    break;
            } else {
                snprintf(one, sizeof one, "%d=none", socks[s].slot);
            }
            int w = snprintf(spec + at, cap - at, "%s%s", at ? ";" : "", one);
            if (w < 0 || (size_t)w >= cap - at) {
                err = bad("cards: the configuration is too long");
                break;
            }
            at += (size_t)w;
        }
        if (val_is_error(&err)) {
            free(spec);
            goto done;
        }
        slots_doc.slots = spec;
        slots_doc.video_card = slots_doc.pci_card = slots_doc.pci_option = NULL;
        slots_doc.video_mode = slots_doc.custom_mode = NULL;
    }
    err = machine_slots_resolve(p, &slots_doc, out);
    free(spec);
    if (val_is_error(&err))
        goto done;

    // Displays: per-device monitor sense and the connected device.
    if (have && (v_cards || v_disp)) {
        if ((err = apply_displays(p, d, out, &startup), val_is_error(&err)))
            goto done;
    } else if (have && !legacy_cards && !legacy_monitor) {
        if ((err = apply_displays(p, d, out, &startup), val_is_error(&err)))
            goto done;
    } else {
        // The legacy arguments: monitor= straps the built-in port (a family
        // token, "none" among them), else its default monitor; each card
        // keeps the monitor the bus gives it.
        const char *def = p->builtin_video ? builtin_default_monitor(p) : NULL;
        out->builtin_sense = def ? builtin_sense(p, def) : MACHINE_SENSE_NONE;
        if (def)
            builtin_set_monitor(p, builtin_row(p, def), out);
        if (legacy_monitor && p->builtin_video && p->builtin_video->slot_monitors) {
            // A port whose monitors are a card kind's rows: the argument names
            // a row ("none" among them).
            const nubus_monitor_t *row = card_monitor_row(builtin_rows(p), legacy->monitor);
            if (!row && strcmp(legacy->monitor, MONITOR_NONE) != 0) {
                err = bad("unknown monitor id '%s' (see catalog.profile)", legacy->monitor);
                goto done;
            }
            out->builtin_sense = row ? row->sense_code : MACHINE_SENSE_NONE;
            builtin_set_monitor(p, row, out);
        } else if (legacy_monitor) {
            if (!p->builtin_video || !p->builtin_video->monitor_sense) {
                err = bad("model '%s' has no configurable built-in video port", p->id);
                goto done;
            }
            if (!p->builtin_video->monitor_sense(legacy->monitor, &out->builtin_sense)) {
                err = bad("unknown monitor id '%s' (see catalog.profile)", legacy->monitor);
                goto done;
            }
        }
        legacy_displays(p, legacy, out);
    }
    if (legacy->video_sense >= 0 && (err = override_sense(p, legacy->video_sense, out), val_is_error(&err)))
        goto done;

    // The built-in video on its generic ROM: its pseudo-slot's entry says so
    for (int i = 0; i < d->n_options; i++) {
        if (strcmp(d->options[i].id, "video_rom") != 0 || strcmp(d->options[i].value, "generic") != 0)
            continue;
        const nubus_slot_decl_t *bv = builtin_video_slot(p);
        slot_opts_t *e = bv ? machine_slots_get_or_add(out, bv->slot) : NULL;
        if (!e) {
            err = bad("options.video_rom: the built-in video has no slot entry");
            goto done;
        }
        e->rom[0] = '\0'; // the substitute, never a file
        e->substitute = true;
    }

    // A card's bus needs that card (storage was read before the cards).
    if ((err = check_card_buses(p, out, d->n_storage, d->storage), val_is_error(&err)))
        goto done;

    // Every slot's seat, as the bus will build it, and each card's ROM
    if ((err = machine_slots_settle(p, out, res), val_is_error(&err)))
        goto done;
    // The description: the root's parameters and each bay; then the Open
    // Firmware variables (V10)
    if ((err = write_description(p, d, n_floppies, out, &startup, desc), val_is_error(&err)))
        goto done;
    if (v_nvram && (err = read_nvram(p, v_nvram, desc_root(desc)), val_is_error(&err)))
        goto done;
done:
    free(out);
    free(d);
    return err;
}
