// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_slots.c
// The boot document's expansion-slot configuration, resolved once.
//
// A document configures a machine's NuBus or PCI slots (no machine has both)
// through `slots=` -- one entry per slot -- and through the sugar every older
// caller uses: video_card= / video_mode= / custom_mode= for the first NuBus
// socket (the builtin slot on a socketless machine), pci_card= / pci_option=
// for the first PCI socket, vrom= / prom= for every slot whose card the file
// provides.  machine_slots_resolve turns all of it into validated per-slot
// entries (slot_opts_t) before the running machine is touched; below it
// nothing knows the sugar exists, and the buses seat each slot from its entry.
//
// Grammar of slots=: entries separated by ';', each `SLOT=CARD[,key=value]*`.
// SLOT is the slot number as `<bus holder>.slot[N]` would
// index it (decimal -- a leading zero is still decimal -- or hex as $A /
// 0xA).  CARD is a card-kind id, `none` for an empty socket (which takes no
// settings), or empty for the slot's own card.  `mode=`, `custom=` and
// `rom=` set the video mode, the custom geometry and the card's ROM file
// (`rom=substitute`: the emulator's substitute declaration ROM); any other key
// is a card option.  Blanks around each part are ignored and an
// empty entry (`;;`, a trailing `;`) is nothing.  Everything else is an
// error, never skipped: a slot named twice, a key given twice, an empty
// field (`,,`, a trailing `,`), a key or value left empty.  A value cannot
// hold ',' or ';'.

#include "machine.h"
#include "machine_config.h"

#include "codec.h"
#include "declrom.h"
#include "machine_profile.h"
#include "nubus.h"
#include "out.h"
#include "prom.h"
#include "system.h"
#include "value.h"
#include "vrom.h"
#include "nubus/card.h"
#include "pci/pci.h"
#include "pci/pci_card.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The expansion bus a model has.
typedef enum { SLOTS_NONE, SLOTS_NUBUS, SLOTS_PCI } slots_bus_t;

static slots_bus_t model_bus(const hw_profile_t *p) {
    if (p->nubus_slots && p->nubus_slots[0].slot)
        return SLOTS_NUBUS;
    if (p->pci_slots && p->pci_slots[0].slot)
        return SLOTS_PCI;
    return SLOTS_NONE;
}

// The NuBus declaration of `slot`, or NULL.
static const nubus_slot_decl_t *nubus_decl(const hw_profile_t *p, int slot) {
    for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot; d++) {
        if (d->slot == slot)
            return d;
    }
    return NULL;
}

// The PCI declaration of `slot`, or NULL.
static const pci_slot_decl_t *pci_decl(const hw_profile_t *p, int slot) {
    for (const pci_slot_decl_t *d = p->pci_slots; d && d->slot; d++) {
        if (d->slot == slot)
            return d;
    }
    return NULL;
}

// The slot first-socket sugar configures: the first SOCKET, or on a NuBus
// machine with none, its first BUILTIN slot (the SE/30's video).  0: none.
static int sugar_slot(const hw_profile_t *p, slots_bus_t bus) {
    if (bus == SLOTS_NUBUS) {
        for (const nubus_slot_decl_t *d = p->nubus_slots; d->slot; d++) {
            if (d->kind == NUBUS_SLOT_SOCKET)
                return d->slot;
        }
        for (const nubus_slot_decl_t *d = p->nubus_slots; d->slot; d++) {
            if (d->kind == NUBUS_SLOT_BUILTIN)
                return d->slot;
        }
        return 0;
    }
    if (bus == SLOTS_PCI) {
        for (const pci_slot_decl_t *d = p->pci_slots; d->slot; d++) {
            if (d->kind == PCI_SLOT_SOCKET)
                return d->slot;
        }
    }
    return 0;
}

// Add option key=value to an entry.  False (with *why) when the key repeats
// or the entry has no room.
static bool add_option(slot_opts_t *e, const char *key, const char *value, const char **why) {
    if (slot_opts_option(e, key)) {
        *why = "option given twice";
        return false;
    }
    if (e->n_options >= SLOT_OPTIONS_MAX) {
        *why = "too many options";
        return false;
    }
    slot_option_t *o = &e->options[e->n_options];
    if (!machine_copy_str(o->key, sizeof o->key, key) || !machine_copy_str(o->value, sizeof o->value, value)) {
        *why = "option too long";
        return false;
    }
    e->n_options++;
    return true;
}

// Parse one slot number: decimal, or hex as $A / 0xA.  A negative errno on garbage.  A
// leading zero is decimal ("09" is 9), never octal.
static int parse_slot_number(const char *s) {
    char *end = NULL;
    const char *digits = s;
    int base = 10;
    if (*s == '$')
        digits = s + 1, base = 16;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        digits = s + 2, base = 16;
    if (!isxdigit((unsigned char)*digits))
        return -EINVAL;
    long v = strtol(digits, &end, base);
    if (!end || *end != '\0' || v <= 0 || v > 255) // a digit is there: isxdigit above
        return -EINVAL;
    return (int)v;
}

// Strip leading and trailing blanks in place.
static char *trim(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t'))
        *--e = '\0';
    return s;
}

// Split one "key=value" field in place, both sides trimmed.  False for a
// field that is not one: no '=', or an empty key or value -- an empty field
// included, in every key=value list (slots= and pci_option=).
static bool split_kv(char *f, const char **key, const char **value) {
    char *eq = strchr(f, '=');
    if (!eq)
        return false;
    *eq = '\0';
    *key = trim(f);
    *value = trim(eq + 1);
    return **key && **value;
}

// Parse the slots= spec into `o`.  Every slot named must exist on the model.
static value_t parse_slots(const hw_profile_t *p, slots_bus_t bus, const char *spec, machine_slots_t *o) {
    if (bus == SLOTS_NONE)
        return val_err("machine.boot: model '%s' has no expansion slots for slots=", p->id);
    char *buf = strdup(spec);
    if (!buf)
        return val_err("machine.boot: out of memory");
    value_t err = val_none();
    char *save_entry = NULL;
    for (char *ent = strtok_r(buf, ";", &save_entry); ent; ent = strtok_r(NULL, ";", &save_entry)) {
        ent = trim(ent);
        if (!*ent)
            continue;
        // Fields split on every comma: an empty one ("9=824gc,,mode=...", a
        // trailing comma) is an error, not skipped.
        char *rest = ent;
        char *head = strsep(&rest, ",");
        char *eq = head ? strchr(head, '=') : NULL;
        if (!eq) {
            err = val_err("machine.boot: slots entry '%s' is not SLOT=CARD", ent);
            break;
        }
        *eq = '\0';
        char *slot_txt = trim(head), *card = trim(eq + 1);
        int slot = parse_slot_number(slot_txt);
        bool declared = bus == SLOTS_NUBUS ? nubus_decl(p, slot) != NULL : pci_decl(p, slot) != NULL;
        if (slot < 0 || !declared) {
            err = val_err("machine.boot: model '%s' has no %s slot '%s'", p->id, bus == SLOTS_NUBUS ? "NuBus" : "PCI",
                          slot_txt);
            break;
        }
        if (machine_slots_find(o, slot)) {
            err = val_err("machine.boot: slots= names slot %d twice", slot);
            break;
        }
        slot_opts_t *e = machine_slots_get_or_add(o, slot);
        if (!e) {
            err = val_err("machine.boot: slots= names too many slots");
            break;
        }
        if (strcmp(card, "none") == 0)
            e->empty = true;
        else if (!machine_copy_str(e->card, sizeof e->card, card)) {
            err = val_err("machine.boot: slot %d: card id '%s' is too long", slot, card);
            break;
        }
        if (e->empty && rest) {
            err = val_err("machine.boot: slot %d: an empty slot takes no settings", slot);
            break;
        }
        for (char *f = strsep(&rest, ","); f; f = strsep(&rest, ",")) {
            const char *key, *value;
            if (!split_kv(f, &key, &value)) {
                err = val_err("machine.boot: slot %d: '%s' is not key=value", slot, trim(f));
                break;
            }
            bool ok = true;
            const char *why = "value too long";
            char *field = NULL;
            size_t field_size = 0;
            if (strcmp(key, "mode") == 0)
                field = e->video_mode, field_size = sizeof e->video_mode;
            else if (strcmp(key, "custom") == 0)
                field = e->custom_mode, field_size = sizeof e->custom_mode;
            else if (strcmp(key, "rom") == 0)
                field = e->rom, field_size = sizeof e->rom;
            if (field && (field[0] || (field == e->rom && e->substitute))) {
                ok = false;
                why = "given twice";
            } else if (field == e->rom && strcmp(value, "substitute") == 0)
                e->substitute = true; // the emulator's substitute ROM, not a file
            else if (field)
                ok = machine_copy_str(field, field_size, value);
            else
                ok = add_option(e, key, value, &why);
            if (!ok) {
                err = val_err("machine.boot: slot %d: %s: %s", slot, key, why);
                break;
            }
        }
        if (val_is_error(&err))
            break;
    }
    free(buf);
    return err;
}

// Is `card` the declared card of one of the model's BUILTIN slots?  With a
// socket on the machine, the first-socket sugar naming it is a no-op.
static bool names_builtin(const hw_profile_t *p, slots_bus_t bus, const char *card) {
    if (bus == SLOTS_NUBUS) {
        for (const nubus_slot_decl_t *d = p->nubus_slots; d->slot; d++) {
            if (d->kind == NUBUS_SLOT_BUILTIN && d->builtin_card_id && strcmp(d->builtin_card_id, card) == 0)
                return sugar_slot(p, bus) != d->slot;
        }
        return false;
    }
    for (const pci_slot_decl_t *d = p->pci_slots; d->slot; d++) {
        if (d->kind != PCI_SLOT_SOCKET && d->builtin_card_id && strcmp(d->builtin_card_id, card) == 0)
            return true;
    }
    return false;
}

// Apply the first-socket sugar (video_card=, video_mode=, custom_mode=,
// pci_card=, pci_option=) to the sugar slot.  It may not contradict an
// explicit slots= entry for the same slot.
static value_t apply_socket_sugar(const hw_profile_t *p, slots_bus_t bus, const boot_config_t *doc,
                                  machine_slots_t *o) {
    bool nubus_sugar = (doc->video_card && *doc->video_card) || (doc->video_mode && *doc->video_mode) ||
                       (doc->custom_mode && *doc->custom_mode);
    bool pci_sugar = (doc->pci_card && *doc->pci_card) || (doc->pci_option && *doc->pci_option);
    if (nubus_sugar && bus != SLOTS_NUBUS) {
        if (doc->video_card && *doc->video_card)
            return val_err("machine.boot: model '%s' has no NuBus slots for video_card '%s'", p->id, doc->video_card);
        return val_err("machine.boot: model '%s' has no NuBus slots for video_mode= / custom_mode=", p->id);
    }
    if (pci_sugar && bus != SLOTS_PCI) {
        if (doc->pci_card && *doc->pci_card)
            return val_err("machine.boot: model '%s' has no PCI slots for pci_card '%s'", p->id, doc->pci_card);
        return val_err("machine.boot: model '%s' has no PCI slots for pci_option=", p->id);
    }
    if (!nubus_sugar && !pci_sugar)
        return val_none();
    int slot = sugar_slot(p, bus);
    if (!slot)
        return val_err("machine.boot: model '%s' has no slot for video_card= / pci_card=", p->id);
    bool existed = machine_slots_find(o, slot) != NULL;
    slot_opts_t *e = machine_slots_get_or_add(o, slot);
    if (!e)
        return val_err("machine.boot: slots= names too many slots");
    const char *card = bus == SLOTS_NUBUS ? doc->video_card : doc->pci_card;
    // Naming a card the model already has built in is accepted and changes
    // nothing: the sugar means "this machine with that card".
    if (card && *card && names_builtin(p, bus, card))
        card = NULL;
    if (card && *card) {
        if (existed && (e->card[0] || e->empty))
            return val_err("machine.boot: %s= and slots= both name the card for slot %d",
                           bus == SLOTS_NUBUS ? "video_card" : "pci_card", slot);
        if (!machine_copy_str(e->card, sizeof e->card, card))
            return val_err("machine.boot: card id '%s' is too long", card);
    }
    if (doc->video_mode && *doc->video_mode) {
        if (e->video_mode[0])
            return val_err("machine.boot: video_mode= and slots= both set the mode of slot %d", slot);
        if (!machine_copy_str(e->video_mode, sizeof e->video_mode, doc->video_mode))
            return val_err("machine.boot: video_mode '%s' is too long", doc->video_mode);
    }
    if (doc->custom_mode && *doc->custom_mode) {
        if (e->custom_mode[0])
            return val_err("machine.boot: custom_mode= and slots= both set the geometry of slot %d", slot);
        if (!machine_copy_str(e->custom_mode, sizeof e->custom_mode, doc->custom_mode))
            return val_err("machine.boot: custom_mode '%s' is too long", doc->custom_mode);
    }
    if (doc->pci_option && *doc->pci_option) {
        char *buf = strdup(doc->pci_option);
        if (!buf)
            return val_err("machine.boot: out of memory");
        value_t err = val_none();
        char *rest = buf;
        for (char *f = strsep(&rest, ","); f; f = strsep(&rest, ",")) {
            const char *key, *value, *why = NULL;
            if (!split_kv(f, &key, &value)) {
                err = val_err("machine.boot: pci_option '%s' is not key=value", trim(f));
                break;
            }
            if (!add_option(e, key, value, &why)) {
                err = val_err("machine.boot: pci_option %s: %s", key, why);
                break;
            }
        }
        free(buf);
        if (val_is_error(&err))
            return err;
    }
    return val_none();
}

// vrom= / prom=: the file is the ROM of every slot whose card it provides --
// configured or declared.  A file whose card the machine does not seat, or a
// vrom= / prom= on a model without that bus, rejects the boot.
static value_t apply_rom_sugar(const hw_profile_t *p, slots_bus_t bus, const boot_config_t *doc, machine_slots_t *o) {
    const char *path = NULL, *card_id = NULL;
    if (doc->vrom && *doc->vrom) {
        vrom_id_t vid;
        if (!vrom_identify_card(doc->vrom, &vid))
            return val_err("machine.boot: vrom '%s' is not a recognised declaration ROM", doc->vrom);
        path = doc->vrom;
        card_id = vid.card_id;
        if (bus != SLOTS_NUBUS)
            return val_err("machine.boot: vrom '%s' is card '%s''s declaration ROM, and model '%s' has no NuBus slots",
                           doc->vrom, card_id, p->id);
    }
    if (doc->prom && *doc->prom) {
        prom_id_t pid;
        if (!prom_identify_card(doc->prom, &pid))
            return val_err("machine.boot: prom '%s' is not a recognised PCI expansion ROM "
                           "(see catalog.proms.identify for what it is instead)",
                           doc->prom);
        if (bus != SLOTS_PCI)
            return val_err("machine.boot: prom '%s' is card '%s''s expansion ROM, and model '%s' has no PCI slots",
                           doc->prom, pid.card_id, p->id);
        path = doc->prom;
        card_id = pid.card_id;
    }
    if (!path)
        return val_none();
    int matched = 0;
    // Every declared slot whose resolved card the file provides.
    for (int i = 0;; i++) {
        int slot = 0;
        const char *kind_id = NULL;
        if (bus == SLOTS_NUBUS) {
            const nubus_slot_decl_t *d = &p->nubus_slots[i];
            if (!d->slot)
                break;
            slot = d->slot;
            const slot_opts_t *e = machine_slots_find(o, slot);
            kind_id = (e && e->empty)                 ? NULL
                      : (e && e->card[0])             ? e->card
                      : d->kind == NUBUS_SLOT_SOCKET  ? d->default_card
                      : d->kind == NUBUS_SLOT_BUILTIN ? d->builtin_card_id
                                                      : NULL;
        } else {
            const pci_slot_decl_t *d = &p->pci_slots[i];
            if (!d->slot)
                break;
            slot = d->slot;
            const slot_opts_t *e = machine_slots_find(o, slot);
            kind_id = (e && e->empty)              ? NULL
                      : (e && e->card[0])          ? e->card
                      : d->kind == PCI_SLOT_SOCKET ? d->default_card
                                                   : d->builtin_card_id;
        }
        if (!kind_id)
            continue;
        // A PCI variant kind (rage128_webgpu) runs its card's ROM.
        if (bus == SLOTS_PCI) {
            const pci_card_kind_t *pk = pci_card_find(kind_id);
            if (pk)
                kind_id = pci_card_rom_id(pk);
        }
        if (strcmp(kind_id, card_id) != 0)
            continue;
        matched++;
        slot_opts_t *e = machine_slots_get_or_add(o, slot);
        if (!e)
            return val_err("machine.boot: slots= names too many slots");
        if (e->rom[0] || e->substitute)
            continue; // slots= named this slot's ROM itself
        if (!machine_copy_str(e->rom, sizeof e->rom, path))
            return val_err("machine.boot: ROM path '%s' is too long", path);
    }
    // A ROM is never a card choice: a file for a card no slot holds is a
    // mistake in the document, not a request to seat that card.
    if (!matched)
        return val_err("machine.boot: '%s' is card '%s''s ROM, and no slot of model '%s' holds that card", path,
                       card_id, p->id);
    return val_none();
}

// Check every entry; with roms_final, also that each card the document named
// resolves its ROM (the ROM sugar has run).  The checks are the buses' own,
// which a restore applies to the entries its checkpoint carries.
static value_t check_entries(const hw_profile_t *profile, slots_bus_t bus, const machine_slots_t *out,
                             bool roms_final) {
    for (int i = 0; i < out->n_slots; i++) {
        char why[256];
        bool ok =
            bus == SLOTS_NUBUS
                ? nubus_slot_entry_check(profile->nubus_slots, profile->id, &out->slots[i], roms_final, why, sizeof why)
                : pci_slot_entry_check(profile->pci_slots, profile->id, &out->slots[i], roms_final, why, sizeof why);
        if (!ok)
            return val_err("machine.boot: %s", why);
    }
    return val_none();
}

// A PCI socket the document says nothing about seats its factory card --
// unless that card runs its own FCode and no offered .prom file provides it:
// then the socket ships empty (a stand-in, where the machine has one, takes
// its place), and says so.  Decided here, by the resolver, and written into
// the entries, so the build never consults the host's offers and a
// checkpoint's description says what the slot holds.
static value_t settle_pci_defaults(const hw_profile_t *p, machine_slots_t *out) {
    for (const pci_slot_decl_t *d = p->pci_slots; d && d->slot; d++) {
        if (d->kind != PCI_SLOT_SOCKET || !d->default_card)
            continue;
        const slot_opts_t *e = machine_slots_find(out, d->slot);
        if (e && (e->empty || e->card[0]))
            continue;
        const pci_card_kind_t *k = pci_card_find(d->default_card);
        if (!k || !k->requires_prom || prom_card_resolvable(pci_card_rom_id(k), e && e->rom[0] ? e->rom : NULL))
            continue;
        char note[192];
        snprintf(note, sizeof note,
                 "PCI slot %d: no expansion ROM available for the %s; the card cannot enumerate without its own "
                 "FCode, so the slot is left empty",
                 d->slot, k->display_name ? k->display_name : k->id);
        out_printf("%s\n", note);
        if (k->monitors)
            system_set_display_note(note); // a display card: the machine may have no screen
        slot_opts_t *empty = machine_slots_get_or_add(out, d->slot);
        if (!empty)
            return val_err("machine.boot: slots= names too many slots");
        *empty = (slot_opts_t){.slot = d->slot, .empty = true};
    }
    return val_none();
}

// Each NuBus slot that seats a card -- the document's, else its built-in or
// factory card -- runs Apple's declaration ROM or the emulator's substitute:
// the substitute when the entry asks for it, its custom geometry needs it, or
// no offered vROM file provides Apple's.  A card that has no substitute and
// whose ROM is not offered leaves its slot empty, and says so.  Decided here,
// by the resolver, and written into the entries, so the build never consults
// the host's offers.
static value_t settle_nubus_seats(const hw_profile_t *p, machine_slots_t *out) {
    for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot; d++) {
        if (d->kind != NUBUS_SLOT_BUILTIN && d->kind != NUBUS_SLOT_SOCKET)
            continue;
        const slot_opts_t *e = machine_slots_find(out, d->slot);
        if (e && e->empty)
            continue;
        const char *card = e && e->card[0]                 ? e->card
                           : d->kind == NUBUS_SLOT_BUILTIN ? d->builtin_card_id
                                                           : d->default_card;
        const nubus_card_kind_t *k = card ? nubus_card_find(card) : NULL;
        if (!k)
            continue;
        slot_opts_t probe = e ? *e : (slot_opts_t){.slot = d->slot};
        bool substitute = nubus_entry_substitute(k, &probe);
        bool missing = k->declrom_bus_size && !substitute && !k->declrom_falls_back &&
                       !vrom_card_resolvable(k->id, probe.rom[0] ? probe.rom : NULL);
        if (!substitute && !missing)
            continue;
        slot_opts_t *w = machine_slots_get_or_add(out, d->slot);
        if (!w)
            return val_err("machine.boot: slots= names too many slots");
        if (missing) {
            char note[192];
            snprintf(note, sizeof note,
                     "NuBus slot $%X: %s: the declaration ROM could not be loaded, so the slot is left empty", d->slot,
                     k->display_name ? k->display_name : k->id);
            out_printf("%s\n", note);
            if (k->monitors)
                system_set_display_note(note); // a display card: the machine may have no screen
            *w = (slot_opts_t){.slot = d->slot, .empty = true};
        } else {
            w->substitute = true;
        }
    }
    return val_none();
}

// A NuBus card's Apple declaration ROM or a PCI card's FCode PROM: read now,
// into the resources the description names it from, and the slot's
// `slot_rom`.  False when it cannot be read.
static bool settle_rom(machine_resources_t *res, machine_slots_t *def, int slot, uint8_t *bytes, size_t size,
                       char *path) {
    char cid[ROM_CONTENT_ID_MAX];
    rom_content_id(cid, sizeof cid, size, codec_crc64(0, bytes, size));
    bool ok = machine_resources_add_card(res, cid, bytes, size, path); // takes the bytes
    free(path);
    const rom_image_t *img = ok ? machine_resources_card(res, cid) : NULL;
    if (img)
        def->slot_rom[slot] = *img;
    return img != NULL;
}

value_t machine_slots_settle(const hw_profile_t *p, machine_slots_t *st, machine_resources_t *res) {
    machine_slots_t *def = calloc(1, sizeof *def);
    if (!def)
        return val_err("machine.boot: out of memory");
    machine_slots_init(def);
    def->slots_definite = true;
    def->builtin_sense = st->builtin_sense;
    def->builtin_connected = st->builtin_connected;
    memcpy(def->builtin_monitor, st->builtin_monitor, sizeof def->builtin_monitor);
    value_t err = val_none();
    if (p->pci_slots) {
        pci_slot_plan_t plan[MACHINE_SLOTS_MAX];
        int n = pci_plan_slots(p->pci_slots, st, plan, MACHINE_SLOTS_MAX);
        for (int i = 0; i < n && !val_is_error(&err); i++) {
            const pci_slot_plan_t *pl = &plan[i];
            if (!pl->entry.slot || def->n_slots >= MACHINE_SLOTS_MAX)
                continue; // a slot nothing describes builds from its declaration alone
            def->slots[def->n_slots++] = pl->entry;
            if (!pl->kind || !pl->kind->requires_prom)
                continue;
            uint8_t *buf = NULL;
            size_t size = 0;
            char *path = NULL;
            if (!prom_load_card(pci_card_rom_id(pl->kind), pl->seat.rom[0] ? pl->seat.rom : NULL, &buf, &size, &path) ||
                !settle_rom(res, def, pl->decl->slot, buf, size, path))
                err = val_err("machine.boot: PCI slot %d: the %s's expansion ROM cannot be read", pl->decl->slot,
                              pl->kind->display_name ? pl->kind->display_name : pl->kind->id);
        }
    } else {
        nubus_slot_plan_t plan[MACHINE_SLOTS_MAX];
        int n = nubus_plan_slots(p->nubus_slots, st, plan, MACHINE_SLOTS_MAX);
        for (const nubus_slot_decl_t *d = p->nubus_slots; d && d->slot && !val_is_error(&err); d++) {
            if (d->slot <= 0 || d->slot >= MACHINE_SLOTS_MAX || def->n_slots >= MACHINE_SLOTS_MAX)
                continue;
            const nubus_slot_plan_t *pl = NULL;
            for (int i = 0; i < n && !pl; i++)
                if (plan[i].decl == d)
                    pl = &plan[i];
            // A slot with no connector takes no card
            slot_opts_t *seat = &def->slots[def->n_slots++];
            *seat = pl ? pl->seat : (slot_opts_t){.slot = d->slot, .empty = true};
            if (!pl || !pl->kind || !pl->kind->declrom_bus_size || seat->substitute)
                continue;
            uint8_t *chip = NULL;
            size_t size = 0;
            char *path = NULL;
            if (declrom_resolve_chip(pl->kind->id, seat->rom[0] ? seat->rom : NULL, pl->kind->declrom_bus_size, &chip,
                                     &size, &path) &&
                settle_rom(res, def, d->slot, chip, size, path))
                continue;
            if (pl->kind->declrom_falls_back) {
                out_printf("NuBus slot $%X: %s: the declaration ROM could not be loaded; running the substitute\n",
                           d->slot, pl->kind->display_name ? pl->kind->display_name : pl->kind->id);
                seat->substitute = true;
            } else {
                out_printf("NuBus slot $%X: %s: the declaration ROM could not be loaded, so the slot is left empty\n",
                           d->slot, pl->kind->display_name ? pl->kind->display_name : pl->kind->id);
                *seat = (slot_opts_t){.slot = d->slot, .empty = true};
            }
        }
    }
    if (!val_is_error(&err))
        *st = *def;
    free(def);
    return err;
}

value_t machine_slots_resolve(const hw_profile_t *profile, const boot_config_t *doc, machine_slots_t *out) {
    slots_bus_t bus = model_bus(profile);
    out->n_slots = 0;
    system_set_display_note(NULL); // this boot's notes only
    value_t err = val_none();
    if (doc->slots && *doc->slots) {
        err = parse_slots(profile, bus, doc->slots, out);
        if (val_is_error(&err))
            return err;
    }
    err = apply_socket_sugar(profile, bus, doc, out);
    if (val_is_error(&err))
        return err;
    // The cards, modes and options, slot by slot -- before the ROM sugar,
    // which needs to know what every slot seats.  Whether a named card's ROM
    // resolves waits for the sugar, which may supply it.
    err = check_entries(profile, bus, out, false);
    if (val_is_error(&err))
        return err;
    err = apply_rom_sugar(profile, bus, doc, out);
    if (val_is_error(&err))
        return err;
    // The ROM sugar may have added entries for declared cards: check them too
    // (their ROM must provide their card, which it does by construction), and
    // now that every ROM is known, that each named card's ROM resolves.
    err = check_entries(profile, bus, out, true);
    if (val_is_error(&err))
        return err;
    return bus == SLOTS_PCI ? settle_pci_defaults(profile, out) : settle_nubus_seats(profile, out);
}
