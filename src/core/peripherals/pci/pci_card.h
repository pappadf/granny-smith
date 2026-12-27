// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pci_card.h
// PCI device abstraction — the analogue of nubus/card.h, and the only
// header a pluggable card driver under pci/cards/ needs.  See
// docs/internals/core/peripherals/pci.md.
//
// Three things live here:
//   * pci_config_decl_t — everything the GENERIC config header
//     (config_space.c) needs to answer a probe and size the device's BARs
//     without ever calling into the driver: identity, class, the writable
//     command bits, the BAR geometry, the expansion-ROM size.
//   * pci_device_ops_t / pci_device_t — one seated device, its vtable and
//     its live header state.  A device is a device: the Bandit's own
//     device-11 header, Grand Central's config presence, Control on the
//     display bus and every future slot card are all instances of this,
//     which is what lets "absent devices read all-ones" be "no device
//     registered here" instead of a hard-coded literal.
//   * pci_card_kind_t — the per-driver descriptor, collected in one
//     explicit registry array in pci.c (the NuBus rule: no linker
//     constructors).  Machines declare topology, cards declare
//     attachment, compatibility is COMPUTED (pci_card_fits_socket).

#ifndef PCI_CARD_H
#define PCI_CARD_H

#include "checkpoint.h"
#include "common.h"
#include "config_space.h"
#include "machine_params.h" // slot_opts_t
#include "memory.h" // memory_interface_t (a BAR's device-handler backing)
#include "object.h" // check_facts_t

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct config;
struct checkpoint;
struct display;
struct object;
struct nubus_monitor; // display fact, shared with the NuBus profile encoder
typedef struct config config_t;
typedef struct checkpoint checkpoint_t;
typedef struct display display_t;

struct pci_bus;
struct pci_device;
typedef struct pci_bus pci_bus_t;
typedef struct pci_device pci_device_t;

// Per-device vtable.  Every hook is optional; NULL hooks are skipped by
// the bus controller.
struct scsi; // peripherals/scsi.h

typedef struct pci_device_ops {
    // Destruction (construction is the kind's `init`).
    void (*teardown)(pci_device_t *dev, config_t *cfg);
    void (*reset)(pci_device_t *dev, config_t *cfg); // PCI RST#

    // A power cycle (machine.restart), ahead of the RST# that follows: the
    // device loses what losing power loses.  NULL takes the bus default
    // (card_slots_power_cycle): reset, zero the VRAM `vram` reports, blank the raster.
    // A device overrides it only for state beyond that.
    void (*power_on)(pci_device_t *dev, config_t *cfg);
    // The device's own VRAM, for that default: its size, with the buffer in
    // *base.  NULL (or 0) for a device with none.
    size_t (*vram)(pci_device_t *dev, uint8_t **base);

    // Config space BEYOND the generic header.  The generic layer answers
    // IDs, class, command/status, the BARs, the expansion-ROM BAR and
    // $3C..$3F; a device that owns more (Bandit's $48/$50, a capability
    // block) implements these and returns true to claim the access.
    // Returning false falls through to the generic behaviour.
    bool (*cfg_read)(pci_device_t *dev, uint32_t reg, uint32_t *out);
    bool (*cfg_write)(pci_device_t *dev, uint32_t reg, uint32_t byte, uint8_t value);

    void (*on_vbl)(pci_device_t *dev, config_t *cfg);
    display_t *(*display)(pci_device_t *dev);
    // The guest physical address of the first byte `display` scans -- its
    // aperture/BAR base plus the scan offset -- or 0 when that frame is not
    // in guest-addressable memory.  What the `framebuffer` node the generic
    // layer attaches to every device with a `display` reports as `base`
    // (display_class.h).  NULL reads 0.
    uint64_t (*fb_base)(pci_device_t *dev);
    void (*checkpoint_save)(pci_device_t *dev, checkpoint_t *cp);
    void (*checkpoint_restore)(pci_device_t *dev, checkpoint_t *cp);
    // Pure: whether what checkpoint_save wrote is one checkpoint_restore can
    // read, without a device (object_life_t check); it may emit facts about
    // the block, keyed by `path`.  NULL: the framing is all there is.
    bool (*checkpoint_check)(checkpoint_t *cp, const char *path, check_facts_t *facts);
    const char *(*name)(const pci_device_t *dev);
} pci_device_ops_t;

// How a device backs one decoded region.  Set once at init through
// pci_bar_backing_iface(); the generic layer decides WHERE and WHEN the
// region appears (the region-registration helper NuBus never had).  The
// backing is the device's own handler, dispatched by the owning bridge
// window; a frame-buffer aperture adds `host_page` (pci_bar_backing_host),
// and its plain-VRAM pages are then host memory.
typedef enum pci_backing_kind {
    PCI_BACKING_NONE = 0, // the BAR decodes nothing (probe hole)
    PCI_BACKING_IFACE, // device handler, dispatched by the bus window
} pci_backing_kind_t;

typedef struct pci_bar_backing {
    pci_backing_kind_t kind;
    const memory_interface_t *iface;
    void *ctx;
    // The host bytes behind the page at BAR offset `off` (page aligned) when
    // the device decodes all of it as its memory, byte for byte in PCI byte
    // order, in its current mode; NULL keeps the page on `iface`.
    uint8_t *(*host_page)(void *ctx, uint32_t off);
} pci_bar_backing_t;

// Which address space a bridge window forwards / a region decodes.  Lives
// here rather than in pci.h because a DEVICE's regions are described in
// this header and pci.h includes it (so `#include "pci.h"` still sees it).
typedef enum pci_space {
    PCI_SPACE_MEM = 0,
    PCI_SPACE_IO,
} pci_space_t;

// A region whose address is NOT BAR-derived: legacy or strapped decode, as
// on parts that predate BAR-based I/O.  Decodes `pci_addr` iff it lies in
// [base, base+span) AND (pci_addr & match_mask) == match_value.
//
// The match pair is what makes ISA-style SPARSE decoding expressible.  A
// mach64 answers only the 64 addresses ((sel << 10) | $2EC) scattered
// through the 64 KB I/O space — it compares just the low 10 bits and uses
// bits 15:10 as a register select — so a plain "claim base..base+size"
// region would have it swallow all 64 KB including addresses it does not
// drive.  Here that is match_mask $3FF, match_value $2EC, span $10000.
// A mask of 0 makes the match vacuous, which is an ordinary contiguous
// claim.
//
// Gated by the command register's space-enable bit exactly like a BAR, so
// a card software has not enabled decodes nothing.  The gate is read from
// cfg.command whenever the decode is derived, so it is never a copy.
#define PCI_FIXED_REGIONS 2

typedef struct pci_fixed_region {
    const memory_interface_t *iface; // NULL = unused entry
    void *ctx;
    pci_space_t space;
    uint32_t base; // PCI address the region starts at
    uint32_t span; // bytes it covers
    uint32_t match_mask; // 0 = contiguous claim, no sparse match
    uint32_t match_value;
} pci_fixed_region_t;

// One seated device.  Per-device private state hangs off `priv`; the bus
// controller never reads it.
struct pci_card_kind;

struct pci_device {
    const pci_device_ops_t *ops;
    struct object *object; // the card's node when it is a card (the source of its log records), else NULL
    const pci_config_decl_t *decl;
    const struct pci_card_kind *kind; // the card kind it was built as (NULL: a family device)
    pci_bus_t *bus; // owning bus (back-pointer, set by pci_bus_add_device)
    int device_num; // IDSEL AD line (11..31); -1 until seated
    int slot_index; // profile slot number; 0 for non-slot devices
    pci_cfg_state_t cfg; // live generic header state (config_space.h)
    // The INTERRUPT_LINE the slot table gives a seated card ($3C), which every
    // RST# puts back (pci_class.c card_reset): the firmware here never writes
    // it, so the slot table is the register's only source.  0 = none.
    uint8_t interrupt_line_seed;
    // The card's raster frame (pci_card_frame_pos): the scheduler cycle of the
    // VBL that last ran its on_vbl, and the period between the last two.
    uint64_t vbl_at, vbl_period;
    void *priv;
    uint8_t *rom; // expansion-ROM image (FCode), or NULL; the device owns it
    size_t rom_size;
    pci_bar_backing_t backing[PCI_BAR_SLOTS]; // BARs 0..5 + the ROM BAR
    pci_fixed_region_t fixed[PCI_FIXED_REGIONS]; // non-BAR strapped decode
    bool priv_owned; // `priv` was allocated with the device (kind priv_size); freed after teardown
};

// Per-card initialiser.  The card's object allocates the device (and `priv`,
// when the kind declares priv_size), sets ops, decl and slot_index, gives it
// its expansion ROM (dev->rom, which `rom` views; NULL for a card without
// one), resets the generic header, then calls this with what the slot's
// seat says (`opts`, never NULL; empty fields mean the card's defaults).
// The device is on no bus yet: the bridge's family seats it once the bus
// exists.  Returns 0 on success; on failure the hook frees only what it
// allocated itself.  A kind with priv_size 0 sets `priv` here.
typedef int (*pci_card_init_fn)(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts);

// What a card kind physically attaches through.  BUILTIN is deliberately
// 0 so a kind that forgets to declare its attachment is conservatively
// excluded from every socket rather than wrongly offered everywhere (the
// NuBus rule, restated).
typedef enum pci_attach {
    PCI_ATTACH_BUILTIN = 0, // soldered-down device the machine names (Control)
    PCI_ATTACH_PCI, // standard 33 MHz 5 V slot — universal
} pci_attach_t;

// One option a variant kind defaults (pci_card_kind_t.variant_defaults).
typedef struct pci_option_default {
    const char *key; // NULL ends the list
    const char *value;
} pci_option_default_t;

// Per-driver descriptor — one static instance per registered driver,
// listed in pci.c's explicit registry array.
// One user-selectable card option, and the values it takes.  `values` is a
// NULL-terminated list of ids; `labels` runs alongside it (same length) and
// may be NULL, in which case the ids are shown.  `default_value` is the id
// the card uses when the document names none, so a dialog can show what "leave it
// alone" means rather than inventing a blank entry.
typedef struct pci_card_option {
    const char *key; // "vram" — what pci_option= carries
    const char *label; // "Video memory"
    const char *const *values; // {"2m", "4m", NULL}
    const char *const *labels; // {"2 MB", "4 MB (expansion module)", NULL}
    // What each value means to the card (a VRAM size, say), alongside
    // `values`; NULL when the card reads the id itself.  See
    // pci_card_option_payload.
    const uint32_t *payloads; // {2 << 20, 4 << 20}
    const char *default_value;
    // Is `value` offered on this host right now?  NULL means every value is.
    // A value that needs a host facility (the Voodoo2's WebGPU rendering)
    // answers false without it, and catalog.profile leaves it out.
    bool (*value_offered)(const char *value);
} pci_card_option_t;

typedef struct pci_card_kind {
    const char *id; // "spinnaker"
    const char *class_name; // its card node's class (NULL: the id)
    // The event types its device registers, each with its saved bit (the
    // class's event table, object.h; NULL: none, or its base card's).
    const event_decl_t *events;
    const char *display_name; // "Apple Accelerated PCI Graphics Card"
    pci_attach_t attach; // drives socket matching (pci_card_fits_socket)
    bool requires_prom; // needs a real FCode expansion-ROM image
    // UI grouping hint: "display" / "scsi" / "network" / "other".  A
    // driver property, not a machine one, so the config dialog can group
    // its pickers without carrying card knowledge.  NULL falls back to
    // "display" when the kind advertises monitors, "other" otherwise.
    // (The device's own class_code lives in its pci_config_decl_t; on
    // Control that field carries the documented Chaos conflation, which
    // is exactly why the UI hint is separate.)
    const char *card_class;
    // The monitors a display card drives (NULL for any other card, and for a
    // variant, which drives its base card's): one nubus_monitor_t row per
    // monitor, its id the monitor_catalog id, carrying the card's sense code
    // and what else its sense hardware answers (ext_sense, ddc).  A slot
    // entry's `monitor` names one of them (or "none"); the bus checks it
    // (card_monitor_check) and gives the card a definite one.
    const struct nubus_monitor *monitors;
    // Construction.  A kind declares its vtable, its config-header
    // declaration, the size of its private state and an `init` hook, and its
    // object builds the device (pci_card_construct).
    const pci_device_ops_t *ops;
    const pci_config_decl_t *decl;
    size_t priv_size; // bytes of zeroed `priv` allocated with the device; 0 = init sets priv
    pci_card_init_fn init;

    // The options a user is offered, DECLARED so a frontend can render a
    // control for each without knowing what card this is.  Sentinel-
    // terminated (an entry whose key is NULL ends the list); NULL means the
    // card takes no options a user should be offered.  An advertised value is
    // accepted by the generic check (pci_card_accepts_option) with no card
    // code; this is the offered set, not the whole accepted set.
    const struct pci_card_option *options;

    // Does the kind take an option key=value it does NOT advertise above (a
    // debugging key, or a hidden value of an advertised one)?  The generic
    // check asks it only after the advertised values.  NULL: nothing beyond
    // them.  Like `views` below, a seam through the KIND, so the generic
    // layer never tests card identity.
    bool (*accepts_option)(const char *key, const char *value);
    // This kind's OWN views under its card node (card_view.h), each
    // presenting the device's private state (pci_device_t.priv).  NULL: none.
    const struct card_view *views;

    // Is the kind OFFERED on this host right now?  NULL means always.  A
    // kind that needs a host facility (the Voodoo2's WebGPU variant needs
    // a WebGPU device) answers false without it: catalog.profile then
    // leaves it out of the socket's card list, so a frontend never offers
    // a choice it cannot honour.  The kind stays REGISTERED regardless —
    // a boot document or a checkpoint may still name it, and the factory
    // falls back on its own.
    bool (*offered)(void);

    // This kind is another kind's variant, reached through one of that card's
    // options, not a card of its own (the Voodoo2's WebGPU rasteriser is the
    // Voodoo2's "Rendering" option).  catalog.profile lists only the card it
    // names; the kind stays registered so a document or checkpoint may name it.
    const char *variant_of;
    // What makes it the variant: the options the base card is built with
    // when the slot's entry does not name them itself (key NULL ends the
    // list).  A variant has no init or options of its own -- the bus
    // builds the base kind with these merged in, and validates the slot's
    // options against the base.
    const struct pci_option_default *variant_defaults;

    // A SCSI controller whose bus is its own child, `<card>.bus` (a 53C825A,
    // in a socket or soldered): the card object's children() declares the
    // bus, and its connect hands the bus to the device through
    // connect_scsi_bus.
    bool brings_scsi_bus;
    void (*connect_scsi_bus)(pci_device_t *dev, struct scsi *bus, struct config *cfg);

    // A pass-through card (the Voodoo2) sits between the display card and
    // the monitor: while it answers display() it holds the output, and the
    // monitor shows it whichever device the monitor is connected to.
    bool passes_through_monitor;
    // Invariants across checkpoint blocks this kind's device takes part in
    // (object.h check_invariant_t; {0}-terminated, NULL: none).  The card
    // class runs every registered kind's (pci_class.c).
    const struct check_invariant *invariants;
} pci_card_kind_t;

// card_registry.c reads a kind's id as its first member
_Static_assert(offsetof(pci_card_kind_t, id) == 0, "a registry kind starts with its id");

// The card whose expansion ROM a kind uses: a variant runs the ROM of the
// card it is a variant of (catalog entries name that card).
static inline const char *pci_card_rom_id(const pci_card_kind_t *k) {
    return k->variant_of ? k->variant_of : k->id;
}

// Registry accessors.  The registry is an explicit list in pci.c.
const pci_card_kind_t *pci_card_find(const char *id);

// The kind that builds `k`: the card a variant names, else `k` itself.
const pci_card_kind_t *pci_card_base(const pci_card_kind_t *k);

// The monitor rows of `k`'s base card (pci_card_kind_t.monitors), or NULL.
const struct nubus_monitor *pci_card_monitors(const pci_card_kind_t *k);

// Does `k` take option key=value?  True when the base kind advertises the
// value among its options, else whatever its accepts_option says.
bool pci_card_accepts_option(const pci_card_kind_t *k, const char *key, const char *value);

// The payload (pci_card_option_t.payloads) of the value the slot's entry
// names for option `key` of `options`, else that of the option's default.
// The value was validated before the boot, so every id resolves; `fallback`
// is returned only when `options` has no `key` row with payloads.
uint32_t pci_card_option_payload(const pci_card_option_t *options, const slot_opts_t *opts, const char *key,
                                 uint32_t fallback);
const pci_card_kind_t *const *pci_card_registry(void);

// For unknown-id error messages: the registered id that differs from `id`
// only by underscores, or NULL.
const char *pci_card_suggest(const char *id);

// Build a device of kind `k`: allocate it and its priv_size bytes of `priv`,
// set ops, decl, kind and slot_index, give it `rom` (rom_size bytes the
// device owns from here on, freed with it; NULL: none), reset the header,
// then run the kind's `init`.  NULL on failure, the ROM freed.  `bus` may be
// NULL (a card's object seats it later; a unit test's bare card).
static inline pci_device_t *pci_card_construct(const struct pci_card_kind *k, pci_bus_t *bus, int slot_index,
                                               config_t *cfg, uint8_t *rom, size_t rom_size, const slot_opts_t *opts) {
    pci_device_t *dev = k->init ? (pci_device_t *)calloc(1, sizeof(*dev)) : NULL;
    if (!dev) {
        free(rom);
        return NULL;
    }
    if (k->priv_size) {
        dev->priv = calloc(1, k->priv_size);
        if (!dev->priv) {
            free(dev);
            free(rom);
            return NULL;
        }
        dev->priv_owned = true;
    }
    dev->ops = k->ops;
    dev->decl = k->decl;
    dev->kind = k;
    dev->slot_index = slot_index;
    dev->bus = bus;
    dev->device_num = -1;
    dev->rom = rom;
    dev->rom_size = rom ? rom_size : 0;
    pci_cfg_reset(dev); // power-on header state, including status_reset
    rom_image_t view = {.data = dev->rom, .size = dev->rom_size};
    if (k->init(dev, cfg, dev->rom ? &view : NULL, opts) != 0) {
        if (dev->priv_owned)
            free(dev->priv);
        free(dev->rom);
        free(dev);
        return NULL;
    }
    return dev;
}

// Release a device a card's object built: its teardown, its expansion ROM,
// the `priv` allocated with it, and the device itself.
static inline void pci_device_free(pci_device_t *dev, config_t *cfg) {
    if (!dev)
        return;
    if (dev->ops && dev->ops->teardown)
        dev->ops->teardown(dev, cfg);
    free(dev->rom);
    if (dev->priv_owned)
        free(dev->priv);
    free(dev);
}

#endif // PCI_CARD_H
