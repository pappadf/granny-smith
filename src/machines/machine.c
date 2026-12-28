// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine.c
// Machine profile registry plus the machine.* object-model surface.

#include "machine.h"
#include "checkpoint_machine.h"
#include "core_singletons.h" // machine_init, catalog_init
#include "drive_catalog.h"
#include "machine_config.h"

#include "cpu.h"
#include "image.h"
#include "image_class.h"
#include "json_value.h"
#include "log.h"
#include "media.h"
#include "nubus.h"
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "platform.h"
#include "platform_hooks.h"
#include "prom.h"
#include "rom.h"
#include "rtc.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "vrom.h"
#include "nubus/card.h"
#include "pci/pci.h"

LOG_CLASS(machine);

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The built-in machine profiles, each defined in its family's machine file
// (compact/compact.c, glue/{se30,iicx,iix}.c (iix.c: the Macintosh IIs too), mdu/{iici,iisi}.c, oss/iifx.c,
// mcu/, av/, pdm/, tnt/, gossamer/, lisa/lisa.c).  Declared here, not in
// machine.h: the registry below is their only reader, so no other file has
// to see every machine.
extern const hw_profile_t machine_plus;
extern const hw_profile_t machine_se30;
extern const hw_profile_t machine_iicx;
extern const hw_profile_t machine_iix;
extern const hw_profile_t machine_iifx;
extern const hw_profile_t machine_iici;
extern const hw_profile_t machine_lisa;
extern const hw_profile_t machine_macxl;
extern const hw_profile_t machine_iisi;
extern const hw_profile_t machine_q700;
extern const hw_profile_t machine_q900;
extern const hw_profile_t machine_q950;
extern const hw_profile_t machine_q840av;
extern const hw_profile_t machine_q660av;
extern const hw_profile_t machine_pm6100;
extern const hw_profile_t machine_pm7100;
extern const hw_profile_t machine_pm8100;
extern const hw_profile_t machine_pm7500;
extern const hw_profile_t machine_pm8500;
extern const hw_profile_t machine_pm9500;
extern const hw_profile_t machine_ans500;
extern const hw_profile_t machine_ans700;
extern const hw_profile_t machine_pmg3dt;
extern const hw_profile_t machine_pmg3mt;
extern const hw_profile_t machine_mac128k;
extern const hw_profile_t machine_mac512k;
extern const hw_profile_t machine_mac512ke;
extern const hw_profile_t machine_se;
extern const hw_profile_t machine_sefdhd;
extern const hw_profile_t machine_classic;
extern const hw_profile_t machine_lc;
extern const hw_profile_t machine_lcii;
extern const hw_profile_t machine_classicii;
extern const hw_profile_t machine_colorclassic;
extern const hw_profile_t machine_pm7200;
extern const hw_profile_t machine_pm7300;
extern const hw_profile_t machine_pm7600;
extern const hw_profile_t machine_pm8600;
extern const hw_profile_t machine_pm9600;
extern const hw_profile_t machine_wgs9150;
extern const hw_profile_t machine_wgs9150_120;
extern const hw_profile_t machine_lciii;
extern const hw_profile_t machine_lciiip; // LC III+
extern const hw_profile_t machine_lc520;
extern const hw_profile_t machine_lc550;
extern const hw_profile_t machine_colorclassicii; // Color Classic II
extern const hw_profile_t machine_c610;
extern const hw_profile_t machine_c650;
extern const hw_profile_t machine_q610;
extern const hw_profile_t machine_q650;
extern const hw_profile_t machine_q800;
extern const hw_profile_t machine_lc475;
extern const hw_profile_t machine_lc575;
extern const hw_profile_t machine_q605;
extern const hw_profile_t machine_macii;
extern const hw_profile_t machine_macii_pmmu;
extern const hw_profile_t machine_maciifdhd;

// Registry of built-in machine profiles.  A static const array iterated
// directly: adding a machine is its extern above plus one entry here (this
// file only), no runtime machine_register(), no MAX_MACHINES cap.
// clang-format off: a renamed entry must not reflow the whole grid
static const hw_profile_t *const builtin_machines[] = {
    &machine_plus,    &machine_se30,           &machine_iicx,        &machine_iix,    &machine_iifx,   &machine_iici,
    &machine_iisi,    &machine_q700,           &machine_q900,        &machine_q950,   &machine_q840av, &machine_q660av,
    &machine_pm6100,  &machine_pm7100,         &machine_pm8100,      &machine_pm7500, &machine_pm8500, &machine_pm9500,
    &machine_ans500,  &machine_ans700,         &machine_pmg3dt,      &machine_pmg3mt, &machine_lisa,   &machine_macxl,
    &machine_mac128k, &machine_mac512k,        &machine_mac512ke,    &machine_se,     &machine_sefdhd, &machine_classic,
    &machine_lcii,    &machine_classicii,      &machine_colorclassic, &machine_pm7300, &machine_pm7600, &machine_pm8600,
    &machine_pm9600,  &machine_wgs9150,        &machine_wgs9150_120, &machine_lciii,  &machine_lciiip, &machine_lc520,
    &machine_lc550,   &machine_colorclassicii, &machine_c610,        &machine_c650,   &machine_q610,   &machine_q650,
    &machine_q800,    &machine_pm7200,         &machine_lc475,       &machine_lc575,  &machine_q605,
    &machine_macii,   &machine_macii_pmmu,     &machine_maciifdhd,   &machine_lc,
};
// clang-format on
static const size_t builtin_machine_count = sizeof(builtin_machines) / sizeof(builtin_machines[0]);

// The families the Model menu groups the models by, in menu order
// (catalog.families; the New Machine dialog's Model menu).  Each model's own
// profile says which one it is in and where (hw_profile_t.menu_family,
// menu_order): no model is named here.  A registered model whose family is
// not one of these is listed under "Other" -- the catalog-families
// integration row fails on that, so a new machine is filed.
static const char *const family_labels[] = {
    "Compact Macs",
    "Macintosh II",
    "Macintosh LC",
    "Quadra and Centris",
    "Power Macintosh (NuBus)",
    "Power Macintosh (PCI)",
    "Power Macintosh G3",
    "Servers",
    "Lisa",
};

// Convert a floppy_kind_t to its wire string ("400k" / "800k" / "hd").
const char *floppy_kind_to_string(floppy_kind_t kind) {
    switch (kind) {
    case FLOPPY_400K:
        return "400k";
    case FLOPPY_800K:
        return "800k";
    case FLOPPY_HD:
        return "hd";
    }
    return "";
}

// Convert an mmu_kind_t to its wire string ("none" / "68030_pmmu" / "68040" /
// "ppc_601" / "ppc_604" / "lisa_segment" / "68851").  This is the value the capability probe exports as
// `mmu.kind` so the debug UI can pick the right register views.
const char *mmu_kind_to_string(mmu_kind_t kind) {
    switch (kind) {
    case MMU_NONE:
        return "none";
    case MMU_68030_PMMU:
        return "68030_pmmu";
    case MMU_LISA_SEGMENT:
        return "lisa_segment";
    case MMU_68040:
        return "68040";
    case MMU_PPC_601:
        return "ppc_601";
    case MMU_PPC_604:
        return "ppc_604";
    case MMU_68851:
        return "68851";
    }
    return "none";
}

// === Media bays ==============================================
// "The Nth default hard disk" and "the default CD-ROM drive" -- what
// machine.attach_hd / attach_cdrom and the headless hd= / cdrom= arguments
// mean -- are the profile's default storage devices, in order.  Derived here
// once so no caller branches on a bus.

int profile_hd_bays(const hw_profile_t *p, media_bay_t *out, int max) {
    return machine_storage_default_bays(p, STORAGE_DEV_HD, out, max);
}

bool profile_cdrom_bay(const hw_profile_t *p, media_bay_t *out) {
    return machine_storage_default_bays(p, STORAGE_DEV_CD, out, 1) == 1;
}

int profile_floppy_count(const hw_profile_t *p) {
    int n = 0;
    for (const floppy_slot_t *s = p ? p->floppy_slots : NULL; s && s->label; s++)
        n++;
    return n;
}

int machine_floppy_count(const struct config *cfg) {
    return (int)desc_int(desc_root(cfg->desc), "floppies", 0);
}

struct scsi *machine_scsi_bus_init(struct object *node, struct config *cfg, const char *name, bool own_node) {
    scsi_t *bus = own_node ? scsi_init_bus(node, cfg->scheduler) : scsi_init_named(node, cfg->scheduler, name);
    if (!bus || !scsi_bus_object(bus))
        return bus;
    // The bus is named by its path: a bay of the configuration on it is
    // "<path>.device[<unit>]"
    char path[OBJ_PATH_MAX];
    object_compute_path(scsi_bus_object(bus), path, sizeof path);
    // Every bay the description configures on this bus is a device[n]
    // object with a medium in it or not.  A CD-ROM drive is there empty (a
    // load restores the device record over it): SCSI is not hot-plug -- the
    // guest's CD driver claims its targets at the boot-time bus scan -- so a
    // drive must exist from power-on, disc or no disc.
    machine_storage_dev_t bays[MACHINE_STORAGE_MAX];
    int n = machine_desc_bays(cfg->desc, bays, MACHINE_STORAGE_MAX);
    for (int i = 0; i < n; i++) {
        const machine_storage_dev_t *d = &bays[i];
        int unit = machine_bay_unit(d->bay, path);
        if (unit < 0)
            continue;
        const struct scsi_cd_drive *drive = machine_cd_drive_model(cfg->machine, d);
        if (drive && d->type == STORAGE_DEV_CD)
            scsi_add_cd_drive(bus, unit, drive);
        char label[64], position[112];
        machine_bay_label(d->bay, label, sizeof label, position, sizeof position);
        scsi_declare_bay(bus, unit, d->type == STORAGE_DEV_CD, label, position);
    }
    return bus;
}

const struct scsi_cd_drive *machine_cd_drive_model(const hw_profile_t *p, const machine_storage_dev_t *d) {
    if (d && d->model[0])
        return scsi_cd_drive_find(d->model); // validated when the document was read
    return p ? p->cdrom_drive : NULL;
}

// Find a machine profile by its id string
const hw_profile_t *machine_find(const char *id) {
    if (!id)
        return NULL;
    for (size_t i = 0; i < builtin_machine_count; ++i) {
        if (strcmp(builtin_machines[i]->id, id) == 0)
            return builtin_machines[i];
    }
    return NULL;
}

// Enumerate the built-in profiles (out_count receives the array length).
const hw_profile_t *const *machine_list(size_t *out_count) {
    if (out_count)
        *out_count = builtin_machine_count;
    return builtin_machines;
}

// The value option `id` has: the configuration's, else the option's default.
static const char *configured_value(const hw_profile_t *p, const char *(*option)(const void *, const char *),
                                    const void *ctx, const char *id) {
    const char *v = option ? option(ctx, id) : NULL;
    if (v)
        return v;
    for (const config_option_decl_t *o = p->options; o && o->id; o++)
        if (strcmp(o->id, id) == 0)
            return o->default_value;
    return NULL;
}

const hw_profile_t *machine_profile_configure(const hw_profile_t *p,
                                              const char *(*option)(const void *ctx, const char *id), const void *ctx,
                                              hw_profile_t *buf) {
    const hw_profile_t *out = p;
    for (const profile_option_tables_t *t = p ? p->option_tables : NULL; t && t->option; t++) {
        const char *v = configured_value(p, option, ctx, t->option);
        if (!v || strcmp(v, t->value) != 0)
            continue;
        if (out == p) {
            *buf = *p;
            out = buf;
        }
        if (t->nubus_slots)
            buf->nubus_slots = t->nubus_slots;
        if (t->board)
            buf->board = t->board;
    }
    return out;
}

static const char *desc_option(const void *ctx, const char *id) {
    return machine_desc_option((const machine_desc_t *)ctx, id);
}

const hw_profile_t *machine_profile_configured(const hw_profile_t *p, const machine_desc_t *desc, hw_profile_t *buf) {
    return machine_profile_configure(p, desc ? desc_option : NULL, desc, buf);
}

// === Object-model class descriptor =========================================
//
// machine is a process-singleton namespace: registered once by core_init
// (machine_init below) and never torn down.  Per-instance attribute getters
// read the running machine (system_config(): an observer, safe to call
// while another machine is being built) rather than `object_data(self)` so the live
// machine state is reflected regardless of when the object was attached
// and how many cfg lifetimes have come and gone since.  Pre-boot reads
// return VK_ERROR — no soft fallbacks; callers gate on `machine.created`.

// Resolve the active machine's config or return VK_ERROR for the named
// attribute.  Every machine.* getter that reads the running machine goes
// through this (or active_profile_or_error), so the "no machine" answer is
// worded once.
static config_t *active_cfg_or_error(const char *attr_name, value_t *out_err) {
    config_t *cfg = system_config();
    if (!cfg || !cfg->machine) {
        *out_err = val_err("machine.%s: no machine booted; check machine.created first", attr_name);
        return NULL;
    }
    return cfg;
}

// Resolve the active profile or return VK_ERROR for the named attribute.
static const hw_profile_t *active_profile_or_error(const char *attr_name, value_t *out_err) {
    config_t *cfg = active_cfg_or_error(attr_name, out_err);
    return cfg ? cfg->machine : NULL;
}

static DEF_GETTER(attr_machine_id) {
    value_t err;
    const hw_profile_t *p = active_profile_or_error("id", &err);
    if (!p)
        return err;
    return val_str(p->id ? p->id : "");
}

// `catalog.models` — every registered model id, in registry order.  Answers
// without a running machine, so a script can iterate the roster instead of
// keeping its own copy of it.
static DEF_GETTER(attr_catalog_models) {
    size_t n = 0;
    const hw_profile_t *const *list = machine_list(&n);
    value_t *items = n ? (value_t *)calloc(n, sizeof(value_t)) : NULL;
    if (n && !items)
        return val_err("catalog.models: out of memory");
    for (size_t i = 0; i < n; i++)
        items[i] = val_str(list[i]->id);
    return val_list(items, n);
}

// Whether profile `p` is filed under one of family_labels.
static bool model_in_families(const hw_profile_t *p) {
    if (!p->menu_family)
        return false;
    for (size_t f = 0; f < sizeof(family_labels) / sizeof(family_labels[0]); f++)
        if (strcmp(family_labels[f], p->menu_family) == 0)
            return true;
    return false;
}

// One `catalog.families` entry: {label, models}.
static value_t family_value(const char *label, value_t *models, size_t n) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "label", val_str(label));
    val_map_put(b, "models", val_list(models, n));
    return val_map_finish(b);
}

// `catalog.families` -- every registered model once, grouped by family in
// menu order, each family in its profiles' menu_order (oldest first):
// [{label, models}].  Models in no known family end in a last "Other" group.
static DEF_GETTER(attr_catalog_families) {
    const size_t nf = sizeof(family_labels) / sizeof(family_labels[0]);
    value_t *groups = (value_t *)calloc(nf + 1, sizeof(value_t));
    const hw_profile_t **members = (const hw_profile_t **)calloc(builtin_machine_count, sizeof(*members));
    if (!groups || !members) {
        free(groups);
        free(members);
        return val_err("catalog.families: out of memory");
    }
    size_t ng = 0;
    for (size_t f = 0; f <= nf; f++) {
        // The family's profiles in menu_order (insertion sort: a few dozen);
        // the pass after the last label gathers the unfiled ones.
        size_t n = 0;
        for (size_t i = 0; i < builtin_machine_count; i++) {
            const hw_profile_t *p = builtin_machines[i];
            bool in =
                f < nf ? (p->menu_family && strcmp(p->menu_family, family_labels[f]) == 0) : !model_in_families(p);
            if (!in)
                continue;
            size_t j = n++;
            while (j > 0 && members[j - 1]->menu_order > p->menu_order) {
                members[j] = members[j - 1];
                j--;
            }
            members[j] = p;
        }
        if (f == nf && n == 0)
            break;
        value_t *items = (value_t *)calloc(n ? n : 1, sizeof(value_t));
        if (!items) {
            for (size_t g = 0; g < ng; g++)
                value_free(&groups[g]);
            free(groups);
            free(members);
            return val_err("catalog.families: out of memory");
        }
        for (size_t k = 0; k < n; k++)
            items[k] = val_str(members[k]->id);
        groups[ng++] = family_value(f < nf ? family_labels[f] : "Other", items, n);
    }
    free(members);
    return val_list(groups, ng);
}

// `machine.config` -- the machine's description as it is now: every
// object's construction parameters, nested as the objects are
// (description.h).  It follows the machine: a run-time attach or eject is in
// it, and it is what a checkpoint writes.
static DEF_GETTER(attr_machine_config) {
    value_t err;
    config_t *cfg = active_cfg_or_error("config", &err);
    if (!cfg)
        return err;
    return desc_value(cfg->desc);
}

// The ejected media (media.h): {source, kind} for each, oldest first.
static DEF_GETTER(attr_machine_ejected) {
    value_t err;
    config_t *cfg = active_cfg_or_error("ejected", &err);
    if (!cfg)
        return err;
    size_t n = (size_t)ejected_count(cfg->desc);
    value_t *items = n ? (value_t *)calloc(n, sizeof(value_t)) : NULL;
    if (n && !items)
        return val_err("machine.ejected: out of memory");
    for (size_t i = 0; i < n; i++) {
        image_medium_t e;
        bool ok = ejected_get(cfg->desc, (int)i, &e);
        value_map_builder_t *m = val_map_new();
        val_map_put(m, "source", val_str(ok && e.name ? e.name : ""));
        val_map_put(m, "kind", val_str(image_kind_name(ok ? (image_kind_t)e.kind : IMAGE_KIND_NONE)));
        items[i] = val_map_finish(m);
        image_medium_clear(&e);
    }
    return val_list(items, n);
}

static DEF_GETTER(attr_machine_name) {
    value_t err;
    const hw_profile_t *p = active_profile_or_error("name", &err);
    if (!p)
        return err;
    return val_str(p->name ? p->name : "");
}

static DEF_GETTER(attr_machine_freq) {
    value_t err;
    const hw_profile_t *p = active_profile_or_error("freq", &err);
    if (!p)
        return err;
    return val_uint(4, p->freq);
}

static DEF_GETTER(attr_machine_ram) {
    value_t err;
    config_t *cfg = active_cfg_or_error("ram", &err);
    if (!cfg)
        return err;
    return val_uint(4, memory_ram_size(cfg->memory_map) / 1024u); // exact: the RAM is ram_kb * 1024 bytes
}

// `machine.ipl` — the level the CPU is actually seeing.  The sources it is
// resolved from are the interrupt router's `pending` (machine_irq.c).
static DEF_GETTER(attr_machine_ipl) {
    value_t err;
    config_t *cfg = active_cfg_or_error("ipl", &err);
    if (!cfg)
        return err;
    if (!cfg->cpu)
        return val_uint(1, 0); // a PowerPC machine has an external-interrupt pin, not an IPL
    return val_uint(1, cpu_get_ipl(cfg->cpu));
}

static DEF_GETTER(attr_machine_created) {
    config_t *cfg = system_config();
    return val_bool(cfg && cfg->machine != NULL);
}

// machine.powered_off — the guest switched the machine off (system_power_off)
static DEF_GETTER(attr_machine_powered_off) {
    return val_bool(system_powered_off());
}

// Build the `capabilities` map of the profile.  Every field is DERIVED
// from the hardware facts + mmu_kind so it can never drift from
// behaviour: the frontend probes this instead of guessing
// from the model's display name.
static value_t build_capabilities(const hw_profile_t *p) {
    value_map_builder_t *cpu = val_map_new();
    val_map_put(cpu, "model", val_int((int64_t)p->cpu_model)); // 68000 / 68020 / 68030 / 68040 / 601 / 604
    val_map_put(cpu, "address_bits", val_int((int64_t)p->address_bits));
    val_map_put(cpu, "fpu", val_bool(profile_has_fpu(p)));

    // Typed, not a bool: the debug panels must tell a 68030 PMMU (show
    // TC/CRP/SRP/TT0/TT1/MMUSR) from the Lisa segment MMU (don't) from none.
    value_map_builder_t *mmu = val_map_new();
    val_map_put(mmu, "present", val_bool(p->mmu_kind != MMU_NONE));
    val_map_put(mmu, "kind", val_str(mmu_kind_to_string(p->mmu_kind)));

    value_map_builder_t *b = val_map_new();
    val_map_put(b, "cpu", val_map_finish(cpu));
    val_map_put(b, "mmu", val_map_finish(mmu));
    // Which expansion buses the machine has (what each slot takes is the
    // tree's `slots` and `cards`).
    val_map_put(b, "nubus", val_bool(p->nubus_slots != NULL));
    val_map_put(b, "pci", val_bool(p->pci_slots != NULL));
    // On-board video digitizer (webcam capture) — gates the camera UI.
    val_map_put(b, "video_in", val_bool(p->has_video_in));
    // On-board audio input (microphone capture) — gates the mic UI.
    val_map_put(b, "audio_in", val_bool(p->has_audio_in));

    // Auxiliary CPU cores (heterogeneous multi-CPU): asserted from data,
    // never from model names — empty list on machines without any.
    value_t *aux = NULL;
    size_t n_aux = 0, cap_aux = 0;
    if (p->aux_cpus) {
        for (const struct aux_cpu_slot *a = p->aux_cpus; a->name; a++) {
            value_map_builder_t *ab = val_map_new();
            val_map_put(ab, "name", val_str(a->name));
            val_map_put(ab, "arch", val_str(a->arch));
            val_map_put(ab, "freq", val_int((int64_t)a->freq));
            val_list_push(&aux, &n_aux, &cap_aux, val_map_finish(ab));
        }
    }
    val_map_put(b, "aux_cpus", val_list(aux, n_aux));
    // The front end's default pacing for the model: Real when set, else Faster.
    val_map_put(b, "realtime_default", val_bool(p->realtime_default));
    return val_map_finish(b);
}

// Build the typed profile map for a registered hw_profile_t: its identity,
// the capability probe, and the machine-description tree (machine_config.c).
static value_t build_profile(const hw_profile_t *p) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(p->id ? p->id : ""));
    val_map_put(b, "name", val_str(p->name ? p->name : ""));
    val_map_put(b, "freq", val_int((int64_t)p->freq));
    val_map_put(b, "capabilities", build_capabilities(p));
    machine_config_put_tree(p, b);
    return val_map_finish(b);
}

// catalog.profile(id) — the model's machine-description tree as a typed map.
// Card availability follows the ROMs offered now, so a reader re-reads it
// after an upload.  Errors when id is empty or names no registered profile.
static DEF_METHOD(catalog_method_profile) {
    const char *id = argv[0].s; // non-empty: the argument is OBJ_ARG_NONEMPTY
    const hw_profile_t *p = machine_find(id);
    if (!p)
        return val_err("catalog.profile: unknown model '%s'", id);
    return build_profile(p);
}

// catalog.default_config(id) — the model's default configuration, as the
// document machine.boot's config= takes.
static DEF_METHOD(catalog_method_default_config) {
    const char *id = argv[0].s;
    const hw_profile_t *p = (id && *id) ? machine_find(id) : NULL;
    if (!p)
        return val_err("catalog.default_config: unknown model '%s'", id ? id : "");
    return machine_config_defaults(p);
}

// === Boot document ==========================================================
//
// machine.boot consumes one atomic, COMPLETE configuration document: model
// and rom are required, every other field falls back to the model's own
// defaults — never to another machine's record (a field the caller did not
// write must not arrive from somewhere the caller cannot see).  All
// validation runs BEFORE the old machine is torn down, so a rejected boot
// leaves the running machine untouched.  machine.restart is the verb for
// "power-cycle this machine".

// Read the document's ROM -- the file, or the two Lisa/XL chips interleaved --
// and check it is a recognised ROM for an emulated machine, compatible with
// `profile`, and exactly the model's ROM size.  On success *bytes is the
// caller's to free and *rom describes it.
static value_t boot_rom_read(const boot_config_t *doc, const hw_profile_t *profile, uint8_t **bytes, rom_image_t *rom,
                             rom_identity_t *id) {
    size_t size = 0;
    uint8_t *data = (doc->rom2 && *doc->rom2) ? rom_load_lisa_pair(doc->rom, doc->rom2, &size)
                                              : rom_read_file(doc->rom, &size, true);
    if (!data) {
        if (doc->rom2 && *doc->rom2)
            return val_err("machine.boot: cannot read the ROM chip pair '%s' / '%s'", doc->rom, doc->rom2);
        return val_err("machine.boot: cannot read rom '%s'", doc->rom);
    }
    const rom_info_t *info = rom_identify_data(data, size, id);
    value_t err = val_none();
    if (!info) {
        err = val_err("machine.boot: rom '%s' is not a recognised ROM image (id %s)", doc->rom,
                      id->id[0] ? id->id : "none");
    } else if (!rom_is_supported(info)) {
        // A real ROM we know, for a machine that is not emulated.
        err = val_err("machine.boot: rom '%s' is the %s, for a machine Granny Smith does not emulate", doc->rom,
                      info->family_name);
    } else {
        bool ok = false;
        for (const char *const *p = info->compatible; *p; p++) {
            if (strcmp(*p, profile->id) == 0) {
                ok = true;
                break;
            }
        }
        if (!ok)
            err = val_err("machine.boot: rom '%s' (%s) is not compatible with model '%s'", doc->rom, info->family_name,
                          profile->id);
        else if (size != profile->rom_size)
            err = val_err("machine.boot: rom '%s' is %zu bytes; %s takes a %u-byte ROM", doc->rom, size, profile->id,
                          profile->rom_size);
    }
    if (val_is_error(&err)) {
        free(data);
        return err;
    }
    out_printf("ROM: %s (id %s)\n", info->family_name, id->id);
    // A damaged dump still boots -- research on damaged or hand-edited images
    // is a legitimate use -- but says which part does not verify.
    if (!id->intact)
        out_printf("Warning: ROM %s — the dump is probably damaged\n", id->reason);
    *bytes = data;
    *rom = (rom_image_t){
        .data = data, .size = size, .path = doc->rom, .path2 = (doc->rom2 && *doc->rom2) ? doc->rom2 : NULL};
    return val_none();
}

// The configuration document (config=, JSON) parsed, with its model and rom
// reconciled against the named arguments.  *out is VK_NONE without one.
static value_t boot_read_config(boot_config_t *doc, value_t *out) {
    *out = val_none();
    if (!doc->config || !*doc->config)
        return val_none();
    char why[160];
    value_t v;
    if (!json_value_parse(doc->config, &v, why, sizeof why))
        return val_err("machine.boot: config: %s", why);
    if (v.kind != VK_MAP) {
        value_free(&v);
        return val_err("machine.boot: config must be a JSON object");
    }
    static const char *const keys[] = {"model",   "rom",   "options",  "floppies", "storage",
                                       "startup", "cards", "displays", "nvram",    NULL};
    const char *unknown = machine_unknown_key(&v, keys);
    if (unknown) {
        value_t err = val_err("machine.boot: config: unknown member '%s'", unknown);
        value_free(&v);
        return err;
    }
    // model and rom may come from either place, but must agree.
    static const char *const ids[] = {"model", "rom"};
    const char **fields[] = {&doc->model, &doc->rom};
    for (int i = 0; i < 2; i++) {
        const value_t *m = value_map_get(&v, ids[i]);
        if (!m)
            continue;
        if (m->kind != VK_STRING) {
            value_free(&v);
            return val_err("machine.boot: config: %s must be a string", ids[i]);
        }
        if (*fields[i] && **fields[i] && strcmp(*fields[i], m->s) != 0) {
            value_t err = val_err("machine.boot: %s= and config's %s disagree", ids[i], ids[i]);
            value_free(&v);
            return err;
        }
        *fields[i] = m->s; // borrowed from v, which outlives the boot
    }
    *out = v;
    return val_none();
}

// Apply one boot document: validate, destroy the running machine, build the
// new one, install it (system_replace_begin, system_install).  Shared by
// machine.boot and headless startup.  Returns VK_NONE on success, VK_ERROR on
// rejection: with the old machine still running when the document failed
// validation, with no machine when the build itself failed.
value_t machine_boot_apply(const boot_config_t *doc_in) {
    boot_config_t doc = *doc_in;
    value_t config;
    value_t cerr = boot_read_config(&doc, &config);
    if (val_is_error(&cerr))
        return cerr;
    value_t result = val_none();
    machine_desc_t *desc = NULL;
    machine_resources_t res = {0};

    // 1. Validation — all of it before anything is built.  The document is
    // the whole specification: nothing is filled in from the previous
    // machine (a field the caller did not write must not arrive from
    // somewhere the caller cannot see).
    const hw_profile_t *profile = NULL;
    if (!doc.model || !*doc.model) {
        result = val_err("machine.boot: model is required (machine.restart power-cycles the running machine)");
        goto out;
    }
    profile = machine_find(doc.model);
    if (!profile) {
        result = val_err("machine.boot: unknown model '%s'", doc.model);
        goto out;
    }
    if (!doc.rom || !*doc.rom) {
        result = val_err("machine.boot: rom is required (machine.restart power-cycles the running machine)");
        goto out;
    }
    // video_sense= is a debug override: 0..7 is the passive sense code, 8..14
    // Apple's indexed numbering for the monitors that answer the extended
    // probe (only the DAFB models them).
    if (doc.video_sense < -1 || doc.video_sense >= 15) {
        result = val_err("machine.boot: video_sense must be 0..14, or -1 for unset (got %d)", doc.video_sense);
        goto out;
    }
    // The card ROMs beside this ROM join the offer registry before the slot
    // check reads it.  Offers are content-addressed and persist, so this only
    // adds, and a ROM booted from another directory than the platform's
    // startup one finds its siblings.
    platform_offer_sibling_card_roms(doc.rom);

    // Everything but the ROM: memory, options, floppies, storage, the startup
    // device, the cards and the displays, from the document and the named
    // arguments it was given as (machine_config.c).
    desc = desc_new();
    if (!desc) {
        result = val_err("machine.boot: out of memory");
        goto out;
    }
    result = machine_config_resolve(profile, config.kind == VK_MAP ? &config : NULL, &doc, desc, &res);
    if (val_is_error(&result))
        goto out;
    // The clock's power-on value: the host's, read here and nowhere in the
    // build, so a machine is what its description says
    desc_set(desc_root(desc), "clock", val_int(rtc_host_local_seconds()));

    // The ROM, read now: the machine is built with it, so a ROM that cannot
    // be read, is unknown, belongs to another model or has the wrong size is
    // a rejected boot, never a machine without a ROM.
    uint8_t *rom_bytes = NULL;
    rom_image_t build_rom;
    rom_identity_t rom_identity;
    result = boot_rom_read(&doc, profile, &rom_bytes, &build_rom, &rom_identity);
    if (val_is_error(&result))
        goto out;
    // The description names the ROM by its content; the build reads the
    // bytes the resolver read (machine_resources_t)
    system_describe_rom(desc, &build_rom);
    res.rom = build_rom;

    // 2. Destroy the running machine, 3. build the new one from the document
    // alone.  Everything that can be checked without a machine was checked
    // above, so what fails from here (the host out of memory) leaves no
    // machine.
    system_replace_begin();
    config_t *cfg = system_create(profile, desc, &res, NULL);
    desc = NULL; // the machine's now (or freed with the failed one)
    free(rom_bytes); // copied into the ROM region
    if (!cfg) {
        system_replace_failed();
        result = val_err("machine.boot: failed to create %s; there is no machine", profile->id);
        goto out;
    }

    // 4. The new machine becomes the active one.
    system_install(cfg, false, platform_pacing());
    // The RAM is ram_kb * 1024 bytes (the memory map's), so the division is exact.
    LOG(2, "Machine booted: %s (%s), RAM: %u KB", profile->name, profile->id, memory_ram_size(cfg->memory_map) / 1024u);
out:
    desc_free(desc);
    machine_resources_free_cards(&res); // the cards copied theirs
    value_free(&config);
    return result;
}

// A boot-document field the caller left out arrives as VK_NONE;
// read it as the "not given" value the document uses: "" or 0.
static const char *boot_str(const value_t *v) {
    return (v->kind == VK_STRING && v->s) ? v->s : "";
}
static uint64_t boot_uint(const value_t *v, uint64_t unset) {
    return v->kind == VK_UINT ? v->u : unset;
}

// machine.boot — atomic, self-contained configuration document.  model and
// rom are required; every other field falls back to the model's own
// defaults.  An explicitly empty value is rejected by the named-argument
// grammar.  Use machine.restart to power-cycle the running machine.
static DEF_METHOD(machine_method_boot) {
    // video_sense= given or not, by its kind: no value is a sentinel, so 255
    // and a value past 32 bits reach the range check below as themselves.
    bool sense_given = argv[5].kind == VK_UINT;
    uint64_t sense = boot_uint(&argv[5], 0);
    if (sense_given && sense > 14)
        return val_err("machine.boot: video_sense must be 0..14, or -1 for unset (got %llu)",
                       (unsigned long long)sense);
    // ram= is a VK_UINT; a value past 32 bits would truncate to some other
    // size (2^32 + 4096 KB reading as 4 MB), so refuse it rather than cast.
    uint64_t ram_kb = boot_uint(&argv[1], 0);
    if (ram_kb > UINT32_MAX)
        return val_err("machine.boot: ram %llu KB is out of range", (unsigned long long)ram_kb);
    boot_config_t doc = {
        .model = boot_str(&argv[0]),
        .ram_kb = (uint32_t)ram_kb,
        .rom = boot_str(&argv[2]),
        .vrom = boot_str(&argv[3]),
        .video_card = boot_str(&argv[4]),
        .video_sense = sense_given ? (int)sense : -1,
        .video_mode = boot_str(&argv[6]),
        .rom2 = boot_str(&argv[7]),
        .custom_mode = boot_str(&argv[8]),
        .monitor = boot_str(&argv[9]),
        .pci_card = boot_str(&argv[10]),
        .prom = boot_str(&argv[11]),
        .pci_option = boot_str(&argv[12]),
        .slots = boot_str(&argv[13]),
        .config = boot_str(&argv[14]),
    };
    value_t err = machine_boot_apply(&doc);
    if (val_is_error(&err))
        return err;
    value_free(&err);
    return val_bool(true);
}

// machine.reset — level 2, a warm reset: the board's /RESET net plus the CPU
// back to its reset vector, with the machine left standing.  Nothing is torn
// down and nothing is rebuilt, so RAM, the PRAM/NVRAM, mounted media and the
// object tree all survive; this is the reset button.
static DEF_METHOD(machine_method_reset) {
    value_t err;
    if (!active_cfg_or_error("reset", &err))
        return err;
    system_machine_reset();
    return val_none();
}

// machine.interrupt_switch — the programmer's interrupt switch, held down
// while `down` (the guest's debugger sees a level-7 interrupt).  Only where
// the model drives one (hw_profile_t.interrupt_switch).
static DEF_METHOD(machine_method_interrupt_switch) {
    value_t err;
    config_t *cfg = active_cfg_or_error("interrupt_switch", &err);
    if (!cfg)
        return err;
    if (!cfg->machine->interrupt_switch)
        return val_err("interrupt_switch: %s drives no interrupt switch", cfg->machine->id);
    bool down = !(argc >= 1 && argv[0].kind == VK_BOOL && !argv[0].b);
    cfg->machine->interrupt_switch(cfg, down);
    return val_none();
}

// machine.restart — level 3, a power cycle: the same complete reset as
// machine.reset, with the RAM cold.  The machine is NOT torn down: switching a
// real machine off and on does not replace its chips, so the PRAM/NVRAM, the
// RTC (still ticking), mounted media, the Caps Lock latch and the LaserWriter
// all survive because nothing destroyed them.
static DEF_METHOD(machine_method_restart) {
    value_t err;
    if (!active_cfg_or_error("restart", &err))
        return err;
    system_machine_power_cycle();
    return val_none();
}

// machine.shutdown — switch the machine off for good: it is stopped and torn
// down, and no machine is left (machine.created is false) until the next
// machine.boot or checkpoint.load.  Unlike machine.restart, nothing survives:
// the media come out of their drives and anything the guest did not save is
// gone.  Its background checkpoint is a separate store (checkpoint.clear).
static DEF_METHOD(machine_method_shutdown) {
    if (!system_shut_down())
        return val_err("machine.shutdown: no machine is running");
    return val_bool(true);
}

// export_ejected(source, dest, [codec]): write the newest ejected medium of
// `source` as it was ejected, the way image.export writes an inserted one.
static DEF_METHOD(machine_method_export_ejected) {
    value_t err;
    config_t *cfg = active_cfg_or_error("export_ejected", &err);
    if (!cfg)
        return err;
    const char *codec = (argc > 2 && argv[2].kind == VK_STRING) ? argv[2].s : NULL;
    for (int i = ejected_count(cfg->desc) - 1; i >= 0; i--) {
        image_medium_t e;
        bool match = ejected_get(cfg->desc, i, &e) && e.name && strcmp(e.name, argv[0].s) == 0;
        image_medium_clear(&e);
        if (!match)
            continue;
        image_t *img = ejected_open(cfg->desc, i);
        if (!img)
            return val_err("machine.export_ejected: '%s' will not reopen", argv[0].s);
        int rc = image_export_to_codec(img, argv[1].s, codec);
        image_close_clean(img);
        if (rc != 0)
            return val_err("machine.export_ejected: failed to write '%s' (refuses to overwrite an existing file)",
                           argv[1].s);
        return val_bool(true);
    }
    return val_err("machine.export_ejected: no ejected medium '%s' (machine.ejected lists them)", argv[0].s);
}

// machine.register(id, created) — record the active machine identity for
// checkpointing. Routes to the platform's system_register_machine.
static DEF_METHOD(machine_method_register) {
    return val_bool(system_register_machine(argv[0].s, argv[1].s) == 0);
}

// Every field is optional to the binder (a field left out, even before a later
// named one, arrives as VK_NONE): model and rom are checked as required inside
// machine_boot_apply so the message can point at machine.restart; the others
// fall back to the model's defaults.

static const arg_decl_t machine_boot_args[] = {
    {.name = "model",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Machine model id (plus / se30 / ...); required"},
    {.name = "ram",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "RAM in KB (one of profile.ram_options)",
     .default_doc = "the model's"},
    {.name = "rom",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_PATH,
     .doc = "ROM file path; required"},
    {.name = "vrom",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_PATH,
     .doc = "Declaration-ROM file: the ROM of every slot whose card it provides",
     .default_doc = "resolved from the offers"},
    {.name = "video_card",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Card id for the first NuBus socket",
     .default_doc = "the slot's"},
    {.name = "video_sense",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Debug override of the connected display's monitor sense: 0..7 (passive), 8..14 (extended, DAFB)",
     .default_doc = "the connected monitor's"},
    {.name = "video_mode",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Video-mode id (see catalog.profile)",
     .default_doc = "the card's"},
    {.name = "rom2",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_PATH,
     .doc = "Lisa/XL second ROM chip (two-chip form)",
     .default_doc = "a single-file rom"},
    {.name = "custom_mode",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Custom resolution WxHxD (generic 8_24 kind)"},
    {.name = "monitor",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Monitor on the built-in port ('none' = unconnected, which hands "
            "the screen to a NuBus card)", .default_doc = "the model's"},
    {.name = "pci_card",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Card id for the first PCI socket",
     .default_doc = "the slot's"},
    {.name = "prom",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_PATH,
     .doc = "PCI expansion-ROM file: the ROM of every slot whose card it provides",
     .default_doc = "resolved from the offers"},
    {.name = "pci_option",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Options for the PCI card, \"key=value[,key=value]\" (e.g. \"vram=4m\")"},
    {.name = "slots",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Per-slot cards, \"SLOT=CARD[,key=value]*;...\" (keys mode / custom / rom, or card options; "
            "CARD none empties a socket)", .default_doc = "the slots' own cards"},
    {.name = "config",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "The configuration document as JSON (see catalog.default_config); the arguments above are "
            "shorthand for parts of it", .default_doc = "the model's default configuration"},
};

static const arg_decl_t machine_register_args[] = {
    {.name = "id",      .kind = VK_STRING, .doc = "Machine identity (UUID-like)"},
    {.name = "created", .kind = VK_STRING, .doc = "Creation timestamp"          },
};

static const arg_decl_t machine_export_ejected_args[] = {
    {.name = "source",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "The ejected medium, by its source as machine.ejected lists it"},
    {.name = "dest",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "Destination file (never overwritten)"},
    {.name = "codec",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "A .dmg's compression, as image.export takes it"},
};

static const arg_decl_t catalog_profile_args[] = {
    {.name = "id", .kind = VK_STRING, .validation_flags = OBJ_ARG_NONEMPTY, .doc = "Machine model id (plus / se30)"},
};

// === machine.attach_hd / attach_cdrom ======================================
// Shorthand for "the Nth hard disk / the CD-ROM drive of the model's default
// configuration" (profile_hd_bays / profile_cdrom_bay), on whatever bus that
// is: the bay's own insert.  Each answers the bay it used, an object
// reference that prints as its path; every other bay is reached by its own
// path (find role=scsi_device, ata_device, disk, floppy_drive) and its own
// insert and eject.

static DEF_METHOD(machine_method_attach_hd) {
    value_t no;
    config_t *cfg = active_cfg_or_error("attach_hd", &no);
    if (!cfg)
        return no;
    media_bay_t bays[MEDIA_HD_BAYS_MAX];
    int n = profile_hd_bays(cfg->machine, bays, MEDIA_HD_BAYS_MAX);
    int64_t which = (argc >= 2 && argv[1].kind == VK_INT) ? argv[1].i : 0;
    if (n == 0)
        return val_err("machine.attach_hd: %s has no hard disk in its default configuration", cfg->machine->name);
    if (which < 0 || which >= n)
        return val_err("machine.attach_hd: hard disk %lld does not exist (%s has %d; a bay's insert takes any "
                       "position)",
                       (long long)which, cfg->machine->name, n);
    char err[256];
    struct object *bay = system_bay_insert(cfg, &bays[which], false, argv[0].s, err, sizeof(err));
    return bay ? val_obj(bay) : val_err("machine.attach_hd: %s", err);
}

static DEF_METHOD(machine_method_attach_cdrom) {
    value_t no;
    config_t *cfg = active_cfg_or_error("attach_cdrom", &no);
    if (!cfg)
        return no;
    media_bay_t bay;
    if (!profile_cdrom_bay(cfg->machine, &bay))
        return val_err("machine.attach_cdrom: %s has no CD-ROM drive in its default configuration", cfg->machine->name);
    char err[256];
    struct object *o = system_bay_insert(cfg, &bay, true, argv[0].s, err, sizeof(err));
    return o ? val_obj(o) : val_err("machine.attach_cdrom: %s", err);
}

// The bay index's default: a named argument after it must stay reachable.
static const value_t k_bay0 = {.kind = VK_INT, .i = 0};

static const arg_decl_t machine_attach_hd_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "Hard-disk image path"                                                   },
    {.name = "bay",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_bay0,
     .doc = "Which of the default configuration's hard disks (0 is the startup disk)"},
};

static const value_t k_down = {.kind = VK_BOOL, .b = true};
static const arg_decl_t machine_interrupt_switch_args[] = {
    {.name = "down",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_down,
     .doc = "Hold the switch down (true) or let it go (false)"},
};

static const arg_decl_t machine_attach_cdrom_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "CD-ROM image path"},
};

static const member_t machine_members[] = {
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Active machine's model id (\"plus\" / \"se30\" / …)",
     .attr = {.type = VK_STRING, .get = attr_machine_id, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "name",
     .doc = "Active machine's human-readable name",
     .attr = {.type = VK_STRING, .get = attr_machine_name, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "freq",
     .doc = "Active machine's CPU clock in Hz",
     .attr = {.type = VK_UINT, .get = attr_machine_freq, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "ram",
     .doc = "Active RAM size in KB",
     .attr = {.type = VK_UINT, .get = attr_machine_ram, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "config",
     .doc = "The machine's description: each object's construction parameters, nested as the objects are",
     .attr = {.type = VK_MAP, .get = attr_machine_config, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "ejected",
     .doc = "Writable disks ejected with their writes, which an insert of the same file continues: {source, kind}",
     .attr = {.type = VK_LIST, .get = attr_machine_ejected, .set = NULL}},

    {.kind = MK_ATTR,
     .name = "ipl",
     .doc = "CPU interrupt level asserted now (0 on a PowerPC machine, which has a single pin)",
     .attr = {.type = VK_UINT, .get = attr_machine_ipl, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "created",
     .doc = "True if a machine has been booted",
     .attr = {.type = VK_BOOL, .get = attr_machine_created, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "powered_off",
     .doc = "True once the guest has switched the machine off (Shut Down on a soft-power model); machine.restart "
            "switches it on", .attr = {.type = VK_BOOL, .get = attr_machine_powered_off, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "boot",
     .examples = EXAMPLES("machine.boot model=plus rom=\"roms/plus.rom\"",
     "machine.boot model=se30 rom=\"roms/se30.rom\" ram=8192"),
     .doc = "Boot a machine from a complete configuration document; fields left out take the model's defaults",
     .method = {.args = machine_boot_args,
                .nargs = sizeof(machine_boot_args) / sizeof(machine_boot_args[0]),
                .result = VK_BOOL,
                .fn = machine_method_boot}},
    {.kind = MK_METHOD,
     .name = "reset",
     .examples = EXAMPLES("machine.reset"),
     .doc = "Warm-reset the running machine: the /RESET net plus the CPU, keeping RAM, PRAM and media",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = machine_method_reset}},
    {.kind = MK_METHOD,
     .name = "restart",
     .examples = EXAMPLES("machine.restart"),
     .doc = "Power-cycle the running machine: a reset with the RAM cold; nothing is rebuilt, so PRAM/NVRAM, "
            "the clock and media survive", .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = machine_method_restart}},
    {.kind = MK_METHOD,
     .name = "interrupt_switch",
     .examples = EXAMPLES("machine.interrupt_switch", "machine.interrupt_switch false"),
     .doc = "Hold the programmer's interrupt switch down, or let it go (where the model drives one)",
     .method =
         {.args = machine_interrupt_switch_args, .nargs = 1, .result = VK_NONE, .fn = machine_method_interrupt_switch}},
    {.kind = MK_METHOD,
     .name = "shutdown",
     .examples = EXAMPLES("machine.shutdown"),
     .doc = "Shut the machine down: stop it and tear it down, leaving no machine until the next boot",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = machine_method_shutdown}},
    {.kind = MK_METHOD,
     .name = "register",
     .flags = M_CAT_ADVANCED,
     .doc = "Record the active machine identity for checkpointing",
     .method = {.args = machine_register_args, .nargs = 2, .result = VK_BOOL, .fn = machine_method_register}},
    {.kind = MK_METHOD,
     .name = "attach_hd",
     .examples = EXAMPLES("machine.attach_hd \"images/system.img\"", "machine.attach_hd \"images/data.img\" 1"),
     .doc = "Attach a hard-disk image to the Nth hard disk of the model's default configuration",
     .method = {.result_doc = "the bay, which prints as its path",
                .args = machine_attach_hd_args,
                .nargs = 2,
                .result = VK_OBJECT,
                .fn = machine_method_attach_hd}},
    {.kind = MK_METHOD,
     .name = "attach_cdrom",
     .examples = EXAMPLES("machine.attach_cdrom \"images/install.iso\""),
     .doc = "Insert a CD-ROM image into the default configuration's CD-ROM drive",
     .method = {.result_doc = "the bay, which prints as its path",
                .args = machine_attach_cdrom_args,
                .nargs = 1,
                .result = VK_OBJECT,
                .fn = machine_method_attach_cdrom}},
    {.kind = MK_METHOD,
     .name = "export_ejected",
     .examples = EXAMPLES("machine.export_ejected \"images/disk.img\" \"out/disk.img\""),
     .doc = "Write an ejected disk (machine.ejected) to a file as it was ejected, as image.export does",
     .method =
         {.args = machine_export_ejected_args, .nargs = 3, .result = VK_BOOL, .fn = machine_method_export_ejected}},
};

static const class_desc_t machine_class = {
    .name = "machine",
    .members = machine_members,
    .n_members = sizeof(machine_members) / sizeof(machine_members[0]),
    .doc = "The emulated computer",
};

// === Lifecycle ============================================================
//
// machine is a process-singleton — registered once by core_init and
// never detached.  Attribute getters read system_config() so the live
// state is reflected regardless of how many cfg lifetimes have come and
// gone since the object was attached.  Both functions are idempotent.

static struct object *s_machine_object = NULL;

// The single `machine` container node (docs/internals/core/object/object-model.md).
// All emulated hardware nests under it; the emulator's own service objects
// (scheduler/debug/storage/…) and the simulated network (appletalk) stay at
// the root as its siblings. Created lazily on first use because some
// hardware singletons (rom_init, vrom_init) run before machine_init in
// core_init and attach to it. The node is a process-singleton: per-cfg
// hardware attaches/detaches across machine.boot cycles, but the container
// itself persists for the process lifetime.
struct object *machine_object(void) {
    if (!s_machine_object) {
        s_machine_object = object_new(&machine_class, NULL, "machine");
        if (s_machine_object) {
            object_set_order(s_machine_object, OBJ_ORDER_MACHINE); // machine sorts first under the root
            object_set_domain(s_machine_object, OBJ_DOMAIN_MACHINE);
            object_attach(object_root(), s_machine_object);
        }
    }
    return s_machine_object;
}

// === catalog =================================================================
//
// What the emulator can build or fit, as opposed to `machine`, the computer
// that exists now: the model roster and each model's configuration shape,
// the card drivers, and the registries of option-ROM files a card can be
// given.  A process singleton created at shell init; every member answers
// without a machine.

static DEF_GETTER(attr_catalog_nubus_cards) {
    return nubus_cards_list();
}

static DEF_GETTER(attr_catalog_pci_cards) {
    return pci_cards_list();
}

// `catalog.hd_models` — the SCSI hard disk models a disk image is presented
// as (the closest one by size): {label, vendor, product, revision, size}.
static DEF_GETTER(attr_catalog_hd_models) {
    int count = drive_catalog_count();
    if (count <= 0)
        return val_list(NULL, 0);
    value_t *items = (value_t *)calloc((size_t)count, sizeof(value_t));
    if (!items)
        return val_err("catalog.hd_models: out of memory");
    for (int i = 0; i < count; i++) {
        const struct drive_model *md = drive_catalog_get(i);
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "label", val_str(md ? md->label : ""));
        val_map_put(b, "vendor", val_str(md ? md->vendor : ""));
        val_map_put(b, "product", val_str(md ? md->product : ""));
        val_map_put(b, "revision", val_str(md ? md->revision : ""));
        val_map_put(b, "size", val_int(md ? (int64_t)md->size : 0));
        items[i] = val_map_finish(b);
    }
    return val_list(items, (size_t)count);
}

static const member_t catalog_members[] = {
    {.kind = MK_ATTR,
     .name = "models",
     .doc = "Every registered model id, in registry order (no machine needed)",
     .attr = {.type = VK_LIST, .get = attr_catalog_models, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "families",
     .doc = "Every registered model grouped by family, each family oldest first: [{label, models}]",
     .attr = {.type = VK_LIST, .get = attr_catalog_families, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "profile",
     .doc = "A model's full configuration shape (typed map, static)",
     .method = {.args = catalog_profile_args, .nargs = 1, .result = VK_MAP, .fn = catalog_method_profile}},
    {.kind = MK_METHOD,
     .name = "default_config",
     .doc = "A model's default configuration, as the document machine.boot's config= takes",
     .method = {.args = catalog_profile_args, .nargs = 1, .result = VK_MAP, .fn = catalog_method_default_config}},
    {.kind = MK_ATTR,
     .name = "nubus_cards",
     .doc = "The ids of all registered NuBus card drivers",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_LIST, .get = attr_catalog_nubus_cards, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "pci_cards",
     .doc = "The ids of all registered PCI card drivers",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_LIST, .get = attr_catalog_pci_cards, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "hd_models",
     .doc = "The SCSI hard disk models an attached image is presented as: [{label, vendor, product, revision, size}]",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_LIST, .get = attr_catalog_hd_models, .set = NULL}},
};

static const class_desc_t catalog_class = {
    .name = "catalog",
    .members = catalog_members,
    .n_members = sizeof(catalog_members) / sizeof(catalog_members[0]),
    .doc = "What the emulator can build or fit: models, card drivers, option ROMs, hard disk models",
};

static struct object *s_catalog_object = NULL;

void catalog_init(void) {
    if (s_catalog_object)
        return;
    s_catalog_object = object_attach_new(object_root(), &catalog_class, NULL, "catalog", "Catalog", OBJ_ORDER_CATALOG);
    if (!s_catalog_object)
        return;
    vrom_init(s_catalog_object); // catalog.vroms
    prom_init(s_catalog_object); // catalog.proms
}

// Update the machine node's display label to the active model name
// ("Macintosh IIcx"), or clear it back to the bare "machine" segment when no
// machine is booted. The profile name is static for the process lifetime, so
// the borrowed pointer stays valid. Called from the install step (system_install).
void machine_set_active_label(const char *name) {
    object_set_label(machine_object(), name);
}

void machine_init(void) {
    (void)machine_object();
}
