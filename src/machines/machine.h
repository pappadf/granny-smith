// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine.h
// Machine-subsystem umbrella header (implementation side).  The PUBLIC
// descriptor + capability types live in core/machine_profile.h (which the
// platform-agnostic core includes); this header pulls those in and adds the
// implementation-only surface: the boot document and its application (the
// profile objects each family's machine file defines are declared in
// machine.c, their one reader).  Core must NOT include this header — only
// machine_profile.h (enforced by the core-layering check).

#ifndef MACHINE_H
#define MACHINE_H

#include "machine_params.h"
#include "machine_profile.h" // public descriptor + registry API
#include "value.h"

// The in-flight boot document: pointers borrow from the caller; NULL/0/-1
// mean "not given" (the model's own defaults fill them; model and rom are
// required).
typedef struct boot_config {
    const char *model;
    uint32_t ram_kb; // 0 = the profile's ram_default
    const char *rom;
    const char *rom2;
    const char *vrom;
    const char *video_card;
    int video_sense; // -1 = not given
    const char *video_mode;
    const char *custom_mode; // "WxHxD" custom resolution (NULL = none)
    // Which monitor is strapped to the machine's BUILT-IN video port.
    // "none" leaves it unconnected, which switches built-in video off and
    // hands the screen to a NuBus card (machine_profile_t.builtin_video).
    const char *monitor; // NULL = machine default
    // Card id for the machine's FIRST PCI socket, mirroring video_card= for
    // NuBus.  Other slots are configured through slots=.
    const char *pci_card;
    // PCI expansion-ROM file, the sibling of vrom= for FCode cards: the ROM
    // of every slot whose card it provides.  NULL resolves from the offered
    // .prom files.
    const char *prom;
    // Options for that same card, as "key=value" pairs separated by commas
    // ("vram=4m", "memory=32m,raster=webgpu").  Which keys mean anything
    // is the CARD's business: the kind's accepts_option() hook accepts or
    // rejects each one before the boot begins, so no card identity leaks
    // into the boot path.
    const char *pci_option;
    // Per-slot configuration: "SLOT=CARD[,key=value]*;..." (machine_slots.c).
    // The sugar above (video_card=, video_mode=, custom_mode=, pci_card=,
    // pci_option=, vrom=, prom=) resolves into the same per-slot entries.
    const char *slots;
    // The configuration document (JSON, machine_config.h): every node the
    // arguments above rewrite into, and the rest -- options, floppies,
    // storage, the startup device, displays.  NULL: the model's defaults.
    const char *config;
    // Headless shorthand: drives added to the storage the document (or the
    // model's default) has, "bus:unit:type[;...]" (type hd or cd), and the
    // floppy positions a caller is about to use (fd1= wants a second drive
    // even where the default configuration leaves that position empty).
    const char *drives;
    int floppies_wanted;
} boot_config_t;

// Apply one boot document: validate, destroy the running machine, build and
// install the new one (machine.c; shared by machine.boot and headless
// startup).  Returns VK_NONE on success; VK_ERROR on rejection -- with the old
// machine still running when the document failed validation, with no machine
// when the build failed.
value_t machine_boot_apply(const boot_config_t *doc);

// Resolve the boot document's expansion-slot configuration -- slots= and the
// sugar (video_card= / video_mode= / custom_mode= for the first NuBus socket,
// pci_card= / pci_option= for the first PCI socket, vrom= / prom= for every
// slot whose card the file provides) -- into validated per-slot entries in
// out->slots / out->n_slots (machine_slots.c).  Every check runs here, before
// the running machine is touched; VK_ERROR names the slot on a rejection.
value_t machine_slots_resolve(const hw_profile_t *profile, const boot_config_t *doc, machine_slots_t *out);

// The resolver's last step for the slots: what each declared slot seats, as
// the bus will build it, and the ROM each card runs, read now into `res`
// (by content id) and each slot's `slot_rom`.  `st` becomes the definite
// table (slots_definite); the build seats nothing and reads no file.
value_t machine_slots_settle(const hw_profile_t *profile, machine_slots_t *st, machine_resources_t *res);

#endif // MACHINE_H
