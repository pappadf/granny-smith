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
//   * pci_card_kind_t — the per-driver descriptor + factory, collected in
//     one explicit registry array in pci.c (the NuBus rule: no linker
//     constructors).  Machines declare topology, cards declare
//     attachment, compatibility is COMPUTED (pci_card_fits_socket).

#ifndef PCI_CARD_H
#define PCI_CARD_H

#include "checkpoint.h"
#include "common.h"
#include "config_space.h"
#include "machine_build_opts.h" // slot_opts_t
#include "memory.h" // memory_interface_t (a BAR's device-handler backing)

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
    // Construction / destruction.  Returns 0 on success.
    int (*init)(pci_device_t *dev, config_t *cfg, checkpoint_t *cp);
    void (*teardown)(pci_device_t *dev, config_t *cfg);
    void (*reset)(pci_device_t *dev, config_t *cfg); // PCI RST#

    // A power cycle (machine.restart), ahead of the RST# that follows: the
    // device loses what losing power loses.  NULL takes the bus default
    // (pci_power_on): reset, zero the VRAM `vram` reports, blank the raster.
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

    // A decoded region changed: BAR `bar` (PCI_ROM_BAR_INDEX for the
    // expansion ROM) is now at `base`, or is no longer decoded (`on` =
    // false).  The generic layer installs/removes the declared backing
    // before calling this; the hook is for devices that must react
    // (re-derive a view, log, invalidate a cache).
    void (*bar_map)(pci_device_t *dev, int bar, uint32_t base, bool on);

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
    const char *(*name)(const pci_device_t *dev);
} pci_device_ops_t;

// How a device backs one decoded region.  Set once at init through
// pci_bar_backing_iface(); the generic layer decides WHERE and WHEN the
// region appears (the region-registration helper NuBus never had).  v1 has
// one backing kind: the device's own handler, dispatched by the owning
// bridge window.  See pci.h for why the host-memory overlay fast path is
// not here yet.
typedef enum pci_backing_kind {
    PCI_BACKING_NONE = 0, // the BAR decodes nothing (probe hole)
    PCI_BACKING_IFACE, // device handler, dispatched by the bus window
} pci_backing_kind_t;

typedef struct pci_bar_backing {
    pci_backing_kind_t kind;
    const memory_interface_t *iface;
    void *ctx;
    bool mapped; // currently decoded at `base`
    uint32_t base; // where it is decoded (valid while mapped)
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
// a card software has not enabled decodes nothing.  The gate is derived
// from cfg.command, so there is no new checkpointed state.
#define PCI_FIXED_REGIONS 2

typedef struct pci_fixed_region {
    const memory_interface_t *iface; // NULL = unused entry
    void *ctx;
    pci_space_t space;
    uint32_t base; // PCI address the region starts at
    uint32_t span; // bytes it covers
    uint32_t match_mask; // 0 = contiguous claim, no sparse match
    uint32_t match_value;
    bool mapped; // command register currently enables this space
} pci_fixed_region_t;

// One seated device.  Per-device private state hangs off `priv`; the bus
// controller never reads it.
struct pci_device {
    const pci_device_ops_t *ops;
    const pci_config_decl_t *decl;
    pci_bus_t *bus; // owning bus (back-pointer, set by pci_bus_add_device)
    int device_num; // IDSEL AD line (11..31); -1 until seated
    int slot_index; // profile slot number; 0 for non-slot devices
    pci_cfg_state_t cfg; // live generic header state (config_space.h)
    void *priv;
    uint8_t *rom; // expansion-ROM image (FCode), or NULL
    size_t rom_size;
    pci_bar_backing_t backing[PCI_BAR_SLOTS]; // BARs 0..5 + the ROM BAR
    pci_fixed_region_t fixed[PCI_FIXED_REGIONS]; // non-BAR strapped decode
    bool priv_owned; // `priv` was allocated by the bus (kind priv_size); freed after teardown
};

// Per-card initialiser: the NuBus-style construction hook.  The bus allocates
// the device (and `priv`, when the kind declares priv_size), sets ops, decl,
// slot_index and bus, resets the generic header, then calls this with what
// the boot document says about the slot (`opts`, never NULL) and, for a card
// with one, its expansion ROM (see pci_card_factory_fn).  So the device is
// whole -- it can raise its slot interrupt -- while it is built.  Returns 0
// on success; on failure the hook frees only what it allocated itself, and
// the bus drops the device.  A kind with priv_size 0 sets `priv` here.
typedef int (*pci_card_init_fn)(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts);

// Per-card constructor (the older form; used when a kind has no `init`).
// The bus controller calls this once per populated
// slot during pci_seat_slots(), with what the boot document says about the
// slot (`opts`, never NULL; empty fields mean the card's defaults): its
// options and its expansion-ROM file.  On a restore `rom` is the expansion
// ROM the card's checkpoint part carries, which a card with one takes instead
// of looking its file up again (NULL on a boot, or when it had none).  Returns
// the new device (the bus takes ownership) or NULL on failure.
typedef pci_device_t *(*pci_card_factory_fn)(int slot_index, config_t *cfg, const rom_image_t *rom,
                                             const slot_opts_t *opts);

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
    // declaration, the size of its private state and an `init` hook, and
    // the bus builds the device (pci_card_construct).  `factory` is the
    // older form, used only when `init` is NULL.
    const pci_device_ops_t *ops;
    const pci_config_decl_t *decl;
    size_t priv_size; // bytes of zeroed `priv` the bus allocates; 0 = init sets priv
    pci_card_init_fn init;
    pci_card_factory_fn factory;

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
    // them.  Like attach_objects below, a seam through the KIND, so the
    // generic layer never tests card identity.
    bool (*accepts_option)(const char *key, const char *value);
    void (*attach_objects)(pci_device_t *dev, struct object *card_node);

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

    // A card that brings its own SCSI bus (a 53C825A in a socket): the
    // machine builds the bus, "pci_<slot>", after the slot walk and hands it
    // over here (machine_card_scsi_buses).  NULL: the card brings no bus.  A
    // soldered controller wired to the board's own bus leaves it NULL, and
    // the board binds it instead.
    void (*attach_scsi_bus)(pci_device_t *dev, struct scsi *bus);
} pci_card_kind_t;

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

// Build a device of kind `k` the way the bus seats one: through its `init`
// hook (allocating the device and its priv_size bytes of `priv`, setting ops,
// decl, slot_index and bus and resetting the header first), else through its
// `factory`.  NULL on failure.  `bus` may be NULL (a unit test's bare card);
// pci_bus_add_device sets it either way.
static inline pci_device_t *pci_card_construct(const pci_card_kind_t *k, pci_bus_t *bus, int slot_index, config_t *cfg,
                                               const rom_image_t *rom, const slot_opts_t *opts) {
    if (!k->init) {
        pci_device_t *dev = k->factory ? k->factory(slot_index, cfg, rom, opts) : NULL;
        if (dev)
            dev->slot_index = slot_index;
        return dev;
    }
    pci_device_t *dev = (pci_device_t *)calloc(1, sizeof(*dev));
    if (!dev)
        return NULL;
    if (k->priv_size) {
        dev->priv = calloc(1, k->priv_size);
        if (!dev->priv) {
            free(dev);
            return NULL;
        }
        dev->priv_owned = true;
    }
    dev->ops = k->ops;
    dev->decl = k->decl;
    dev->slot_index = slot_index;
    dev->bus = bus;
    pci_cfg_reset(dev); // power-on header state, including status_reset
    if (k->init(dev, cfg, rom, opts) != 0) {
        if (dev->priv_owned)
            free(dev->priv);
        free(dev);
        return NULL;
    }
    return dev;
}

// Release a device the bus built: its teardown, its expansion ROM, the
// `priv` the bus allocated for it, and the device itself.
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
