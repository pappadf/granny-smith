// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_params.h
// The machine's construction parameters, as typed views of its description
// (description.h).  The description is the authority: a tree of each
// object's parameters keyed by its path.  What a constructor needs in C form
// is read from it here -- a slot's seat, a bay, the startup device -- and
// written back the same way.
//
// The root entry ("machine") holds what the machine as a whole is built
// with:
//
//   model            the profile id
//   ram_kb           RAM in KB
//   rom              the ROM by content: {id, size, crc64, checksum, path, path2}
//   floppies         how many floppy drives
//   options          {option id: value id}, every declared option present
//   startup          {none, bay, type, partition}: the startup device
//   nvram            {name: value}: Open Firmware variables, in order
//   clock            the clock's power-on value, Mac seconds (the host's
//                    local time when the boot document was resolved)
//   builtin_sense    the built-in video port's sense code
//   builtin_monitor  its monitor row ("" where the port has none)
//   builtin_connected  whether its display is the one shown
//   builtin_startup  {slot, record}: its startup video mode's slot record
//   slots            each declared slot's seat, and each card's ROM by content
//   ejected          the writable media ejected with their writes
//
// A bay (a SCSI or ATA device, the Lisa's ProFile) is the entry at its
// canonical path, {type, label, model}; the medium in it is the entry
// "<bay>.image" (class image, the medium's parameters).

#ifndef GS_CORE_MACHINE_PARAMS_H
#define GS_CORE_MACHINE_PARAMS_H

#include "description.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// A ROM image: its bytes, their size and the file they came from (`path2`:
// the second chip of a Lisa pair).  The bytes are borrowed from whoever
// resolved them (machine_resources_t).
typedef struct rom_image {
    const uint8_t *data;
    size_t size;
    const char *path;
    const char *path2;
} rom_image_t;

// The content id a description names a ROM by: its size and a CRC-64 of its
// bytes ("rom-<size>-<crc64 hex>").
#define ROM_CONTENT_ID_MAX 64
void rom_content_id(char *out, size_t n, uint64_t size, uint64_t crc64);

// One card option (a PCI card's vram=, memory=, raster=...).
#define SLOT_OPTION_KEY_MAX   24
#define SLOT_OPTION_VALUE_MAX 48
typedef struct slot_option {
    char key[SLOT_OPTION_KEY_MAX];
    char value[SLOT_OPTION_VALUE_MAX];
} slot_option_t;

// The sense code of a connector with nothing plugged in: every line open.
// Every Apple video device reads it as "no monitor" and turns its output off.
#define MACHINE_SENSE_NONE 7

// One slot of the machine's expansion bus (NuBus or PCI -- no machine has
// both): the card seated, how it is built, and the ROM it carries.  A slot's
// parameters.
#define SLOT_OPTIONS_MAX     4
#define SLOT_ROM_PATH_MAX    512
#define NUBUS_MONITOR_ID_MAX 24
typedef struct slot_opts {
    int slot; // the slot number, as `<bus holder>.slot[N]`
    char card[32]; // card-kind id; "" = the slot's declared card
    bool empty; // the socket is left empty
    char video_mode[40]; // "monitor_Nbpp" mode id; "" = the card's default
    char custom_mode[40]; // "WxHxD" custom geometry (substitute ROM); "" = none
    char rom[SLOT_ROM_PATH_MAX]; // declaration ROM / FCode PROM file; "" = the catalog
    // The card runs the emulator's substitute declaration ROM instead of
    // Apple's: asked for (`rom=substitute`), needed (a custom geometry), or
    // decided by the bus when the card's own ROM is not offered.
    bool substitute;
    // The monitor on the card's video connector: one of the card kind's
    // monitor rows (nubus_monitor_t.id), or "none".  A card without video
    // leaves it "".
    char monitor[NUBUS_MONITOR_ID_MAX];
    // The code the connector's sense lines read: the monitor row's, or
    // MACHINE_SENSE_NONE with none plugged in (or the video_sense= override).
    uint8_t sense;
    // The monitor on this card is the one the machine shows.
    bool connected;
    int n_options;
    slot_option_t options[SLOT_OPTIONS_MAX];
} slot_opts_t;

#define MACHINE_SLOTS_MAX 16

// A slot's seat as a description value, and back.  slot_opts_from_value is
// false for a value that is not one (a field missing, of another kind, too
// long for its buffer, an option count out of range).
value_t slot_opts_value(const slot_opts_t *e);
// A definite seat as the root's `slots` lists it: its parameters and, when
// its card runs a ROM file, that ROM by content (`rom_content`) and the file
// it came from (`rom_hint`).
value_t machine_slot_seat_value(const slot_opts_t *e, const rom_image_t *rom);
bool slot_opts_from_value(const value_t *v, slot_opts_t *e);

// Make a seat safe to read and say whether its fixed facts hold: the slot it
// names is `slot` (when it seats a card) and its sense is a sense code.
static inline bool slot_opts_sanitize(slot_opts_t *e, int slot) {
    e->card[sizeof e->card - 1] = '\0';
    e->video_mode[sizeof e->video_mode - 1] = '\0';
    e->custom_mode[sizeof e->custom_mode - 1] = '\0';
    e->rom[sizeof e->rom - 1] = '\0';
    e->monitor[sizeof e->monitor - 1] = '\0';
    if (e->n_options < 0 || e->n_options > SLOT_OPTIONS_MAX)
        return false;
    for (int i = 0; i < e->n_options; i++) {
        e->options[i].key[sizeof e->options[i].key - 1] = '\0';
        e->options[i].value[sizeof e->options[i].value - 1] = '\0';
    }
    if (e->sense > MACHINE_SENSE_NONE)
        return false;
    return !e->card[0] || e->slot == slot;
}

// The value of option `key` in a slot entry, or NULL.
static inline const char *slot_opts_option(const slot_opts_t *e, const char *key) {
    for (int i = 0; e && i < e->n_options; i++) {
        if (strcmp(e->options[i].key, key) == 0)
            return e->options[i].value;
    }
    return NULL;
}

// The expansion slots: as a bus builds them, the root's `slots` (definite
// seats, each card's ROM bytes beside it) and the built-in video port's
// strap; in the resolver, before machine_slots_settle, the document's
// entries (not definite: the plan completes them from each slot's
// declaration).
typedef struct machine_slots {
    bool slots_definite;
    int n_slots;
    slot_opts_t slots[MACHINE_SLOTS_MAX];
    rom_image_t slot_rom[MACHINE_SLOTS_MAX]; // by slot number: a definite card's ROM
    uint8_t builtin_sense;
    char builtin_monitor[NUBUS_MONITOR_ID_MAX];
    bool builtin_connected;
} machine_slots_t;

static inline void machine_slots_init(machine_slots_t *s) {
    memset(s, 0, sizeof *s);
    s->builtin_sense = MACHINE_SENSE_NONE;
}

// The entry for `slot`, or NULL.
static inline const slot_opts_t *machine_slots_find(const machine_slots_t *o, int slot) {
    for (int i = 0; o && i < o->n_slots; i++) {
        if (o->slots[i].slot == slot)
            return &o->slots[i];
    }
    return NULL;
}

// The entry for `slot`, created empty when absent; NULL when full.
static inline slot_opts_t *machine_slots_get_or_add(machine_slots_t *o, int slot) {
    for (int i = 0; i < o->n_slots; i++) {
        if (o->slots[i].slot == slot)
            return &o->slots[i];
    }
    if (o->n_slots >= MACHINE_SLOTS_MAX)
        return NULL;
    slot_opts_t *e = &o->slots[o->n_slots++];
    memset(e, 0, sizeof *e);
    e->slot = slot;
    return e;
}

// --- Bays ---------------------------------------------------------------------

// One bay's parameters: its canonical path ("machine.scsi.bus.device[0]",
// "machine.board.grackle.heathrow.ata.channel[1].device[0]",
// "machine.disk"), the media it takes (STORAGE_DEV_HD / STORAGE_DEV_CD,
// machine_config_decl.h), and a SCSI CD-ROM drive's model ("" = the
// profile's).  The bay is an object whether or not a medium is in it.
#define MACHINE_STORAGE_MAX       24
#define MACHINE_STORAGE_BAY_MAX   96
#define MACHINE_STORAGE_MODEL_MAX 24
typedef struct machine_storage_dev {
    char bay[MACHINE_STORAGE_BAY_MAX];
    unsigned type;
    char model[MACHINE_STORAGE_MODEL_MAX];
} machine_storage_dev_t;

// Every bay the description configures (entries with a `type`), in the
// order they were added: the count (at most `max` written).
int machine_desc_bays(const machine_desc_t *d, machine_storage_dev_t *out, int max);
// Add a bay to the description (`label` the shown name, may be NULL); true
// when it is there (added now or before).
bool machine_desc_add_bay(machine_desc_t *d, const machine_storage_dev_t *bay, const char *label);
// The type of the bay at `path` (0: no such bay).
unsigned machine_desc_bay_type(const machine_desc_t *d, const char *path);

// The startup device: the device the family's seeding step records in its
// parameter memory before the first instruction.
typedef struct machine_startup {
    bool none; // "no default -- let the ROM search"
    char bay[MACHINE_STORAGE_BAY_MAX]; // its bay's path; "" with !none: nothing to seed
    unsigned type;
    int partition; // the partition to start from (0: the disk)
} machine_startup_t;

value_t machine_startup_value(const machine_startup_t *s);
// False when the root has no startup entry (nothing to seed).
bool machine_desc_startup(const machine_desc_t *d, machine_startup_t *out);

// --- The root's other parameters ----------------------------------------------

// The clock's power-on value (`clock`, Mac seconds): the host's local time
// when the resolver read the boot document.  0 when the root has none.
uint32_t machine_desc_clock(const machine_desc_t *d);

// The value the machine's option `id` has, or NULL.
const char *machine_desc_option(const machine_desc_t *d, const char *id);

// Room for a description's Open Firmware variables, packed: name, NUL,
// value, NUL, back to back (of_nvram_setenv_packed).
#define MACHINE_OF_VARS_BYTES 4096
// The `nvram` variables packed into `buf`: their count (0 when none, or
// when they do not fit).
int machine_desc_of_vars(const machine_desc_t *d, char *buf, size_t cap);

// The built-in port's startup mode: its slot (0: none chosen) and record.
bool machine_desc_builtin_startup(const machine_desc_t *d, int *slot, uint8_t record[8]);

// The machine's slots as a bus builds them (see machine_slots_t), the
// built-in port's strap and each definite card's ROM bytes from
// `resources`.  False when the description's slot table is malformed.
struct machine_resources;
bool machine_desc_slots(const machine_desc_t *d, const struct machine_resources *res, machine_slots_t *out);

// --- Resources -------------------------------------------------------------------
//
// The bytes the description names by content id, resolved before the build:
// the main ROM and each card ROM.  The build reads them, never a file or an
// offer registry.

typedef struct machine_resources {
    rom_image_t rom;
    struct {
        char id[ROM_CONTENT_ID_MAX];
        rom_image_t image; // owned
    } card[MACHINE_SLOTS_MAX];
    int n_cards;
} machine_resources_t;

// The card ROM with content id `id` (NULL: none).
const rom_image_t *machine_resources_card(const machine_resources_t *r, const char *id);
// Take ownership of a card ROM's bytes (copied path), kept or freed.  False when
// full.
bool machine_resources_add_card(machine_resources_t *r, const char *id, uint8_t *data, size_t size, const char *path);
// Free the card ROMs (the main ROM's bytes are the caller's).
void machine_resources_free_cards(machine_resources_t *r);

#endif // GS_CORE_MACHINE_PARAMS_H
