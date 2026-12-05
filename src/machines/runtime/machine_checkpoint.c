// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_checkpoint.c — the checkpoint parts every family shares.  See the
// header.

#include "machine_checkpoint.h"

#include "adb.h"
#include "appletalk.h"
#include "asc.h"
#include "checkpoint.h"
#include "checkpoint_images.h"
#include "cpu.h"
#include "cuda.h"
#include "dbdma.h"
#include "debug.h"
#include "egret.h"
#include "floppy.h"
#include "iop.h"
#include "iw_printer.h"
#include "keyboard.h"
#include "macroman.h"
#include "memory.h"
#include "mmu.h"
#include "mmu_checkpoint.h"
#include "mouse.h"
#include "nubus.h"
#include "ppc.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_mesh.h"
#include "sonic.h"
#include "sound.h"
#include "system.h"
#include "system_internal.h"
#include "via.h"

// The shared part-save adapters (machine_checkpoint.h): one typed call each.
MACHINE_PART_SAVE_EXTERN(memory, memory_map_checkpoint, memory_map_t)
MACHINE_PART_LOAD_EXTERN(memory, memory_map_load, memory_map_t)
// The CPU: on the 040 families its block carries the MMU register file too
MACHINE_PART_SAVE_EXTERN(cpu, cpu_checkpoint, cpu_t)
MACHINE_PART_LOAD_EXTERN(cpu, cpu_load, cpu_t)
MACHINE_PART_SAVE_EXTERN(ppc, ppc_checkpoint, ppc_t)
MACHINE_PART_LOAD_EXTERN(ppc, ppc_load, ppc_t)
MACHINE_PART_SAVE_EXTERN(scheduler, scheduler_checkpoint, struct scheduler)
MACHINE_PART_LOAD_EXTERN(scheduler, scheduler_load, struct scheduler)
MACHINE_PART_SAVE_EXTERN(rtc, rtc_checkpoint, rtc_t)
MACHINE_PART_LOAD_EXTERN(rtc, rtc_load, rtc_t)
MACHINE_PART_SAVE_EXTERN(scc, scc_checkpoint, scc_t)
MACHINE_PART_LOAD_EXTERN(scc, scc_load, scc_t)
MACHINE_PART_SAVE_EXTERN(atalk, atalk_conn_checkpoint, atalk_conn_t)
MACHINE_PART_LOAD_EXTERN(atalk, atalk_conn_load, atalk_conn_t)
MACHINE_PART_SAVE_EXTERN(via, via_checkpoint, via_t)
MACHINE_PART_LOAD_EXTERN(via, via_load, via_t)
MACHINE_PART_SAVE_EXTERN(adb, adb_checkpoint, adb_t)
MACHINE_PART_LOAD_EXTERN(adb, adb_load, adb_t)
void part_power_on_adb(void *obj) {
    adb_power_on((adb_t *)obj);
}
MACHINE_PART_SAVE_EXTERN(scsi, scsi_checkpoint, scsi_t)
MACHINE_PART_LOAD_EXTERN(scsi, scsi_load, scsi_t)
MACHINE_PART_SAVE_EXTERN(asc, asc_checkpoint, asc_t)
MACHINE_PART_LOAD_EXTERN(asc, asc_load, asc_t)
MACHINE_PART_SAVE_EXTERN(floppy, floppy_checkpoint, floppy_t)
MACHINE_PART_LOAD_EXTERN(floppy, floppy_load, floppy_t)
MACHINE_PART_SAVE_EXTERN(keyboard, keyboard_checkpoint, keyboard_t)
MACHINE_PART_LOAD_EXTERN(keyboard, keyboard_load, keyboard_t)
MACHINE_PART_SAVE_EXTERN(mouse, mouse_checkpoint, mouse_t)
MACHINE_PART_LOAD_EXTERN(mouse, mouse_load, mouse_t)
MACHINE_PART_SAVE_EXTERN(sound, sound_checkpoint, sound_t)
MACHINE_PART_LOAD_EXTERN(sound, sound_load, sound_t)
MACHINE_PART_SAVE_EXTERN(mmu, mmu_checkpoint_save, mmu_state_t)
MACHINE_PART_SAVE_EXTERN(scsi96, scsi_53c96_checkpoint, scsi_53c96_t)
MACHINE_PART_LOAD_EXTERN(scsi96, scsi_53c96_load, scsi_53c96_t)
MACHINE_PART_SAVE_EXTERN(sonic, sonic_checkpoint, sonic_t)
MACHINE_PART_LOAD_EXTERN(sonic, sonic_load, sonic_t)
MACHINE_PART_SAVE_EXTERN(egret, egret_checkpoint, egret_t)
MACHINE_PART_LOAD_EXTERN(egret, egret_load, egret_t)
MACHINE_PART_SAVE_EXTERN(iop, iop_checkpoint, iop_t)
MACHINE_PART_LOAD_EXTERN(iop, iop_load, iop_t)
MACHINE_PART_SAVE_EXTERN(cuda, cuda_checkpoint, cuda_t)
MACHINE_PART_LOAD_EXTERN(cuda, cuda_load, cuda_t)
MACHINE_PART_SAVE_EXTERN(dbdma, dbdma_checkpoint, dbdma_t)
MACHINE_PART_LOAD_EXTERN(dbdma, dbdma_load, dbdma_t)
MACHINE_PART_SAVE_EXTERN(mesh, mesh_checkpoint, mesh_t)
MACHINE_PART_LOAD_EXTERN(mesh, mesh_load, mesh_t)

MACHINE_PART_SAVE(iw_printer_checkpoint, iw_printer_t)

// A Macintosh print job's title: the foreground application's name, the
// Pascal string in the low-memory global CurApName ($910, 32 bytes).
static bool mac_print_title(char *out, size_t cap) {
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    bool xl = dif && dif->translate_mac;
    uint8_t name[32];
    for (uint32_t i = 0; i < sizeof(name); i++)
        name[i] = memory_debug_read_uint8(xl ? debug_mac_xlate(0x910 + i) : 0x910 + i);
    size_t len = name[0];
    if (len == 0 || len > 31)
        return false;
    // Not a name (uninitialised memory at the boot prompt): no title
    for (size_t i = 1; i <= len; i++)
        if (name[i] < 0x20 || name[i] == 0x7F)
            return false;
    macroman_to_utf8(name + 1, len, out, cap);
    return true;
}

MACHINE_PART_LOAD_EXTERN(iw_printer, iw_printer_load, iw_printer_t)

void machine_part_imagewriter(config_t *cfg, checkpoint_t *cp, bool lisa) {
    // HSKi reaches the SCC's /CTS uninverted (Guide to the Macintosh Family
    // Hardware, 2nd ed., Table 10-1): a ready printer holds its DTR high, so
    // /CTS reads high -- RR0's CTS bit clear.  The Lisa wires Serial A's DSR
    // to /SYNC itself (lisa.c) and has no handshake on Serial B.
    static const iw_port_wiring_t mac[2] = {
        {true, SCC_PIN_CTS, false},
        {true, SCC_PIN_CTS, false}
    };
    static const iw_port_wiring_t lisa_wiring[2] = {
        {false, SCC_PIN_SYNC, true },
        {false, SCC_PIN_CTS,  false}
    };
    cfg->imagewriter = iw_printer_new(cfg->scheduler, cfg->scc, lisa ? lisa_wiring : mac);
    if (!cfg->imagewriter) {
        if (cp)
            checkpoint_set_error(cp); // the checkpoint's printer cannot be built
        return;
    }
    if (!lisa)
        iw_printer_set_title_source(cfg->imagewriter, mac_print_title);
    // A fresh boot plugs in the configuration's printer (a restore keeps the
    // checkpoint's): on the port AppleTalk leaves free -- the modem port while
    // it is active, else the printer port; the Lisa's Serial A
    const char *choice = cp ? NULL : machine_build_opts_option(&cfg->build_opts, "imagewriter");
    if (choice && strcmp(choice, "none") != 0) {
        const char *atalk = machine_build_opts_option(&cfg->build_opts, "appletalk");
        bool atalk_active = !atalk || strcmp(atalk, "inactive") != 0;
        iw_connection_t conn = (lisa || atalk_active) ? IW_CONN_SERIAL_A : IW_CONN_SERIAL_B;
        iw_model_t model = strcmp(choice, "imagewriter") == 0 ? IW_MODEL_IW1 : IW_MODEL_IW2;
        iw_printer_install(cfg->imagewriter, model, conn);
    }
    machine_part_object(cfg, cp, iw_printer_object(cfg->imagewriter)); // machine.printer
    // The AppleTalk ImageWriter: on the network beside the LaserWriter on
    // every machine with AppleTalk, whatever is on the serial ports (#345)
    if (!cfg->atalk)
        return;
    cfg->atalk_imagewriter = iw_printer_new_network(cfg->scheduler);
    if (!cfg->atalk_imagewriter) {
        if (cp)
            checkpoint_set_error(cp);
        return;
    }
    if (!lisa)
        iw_printer_set_title_source(cfg->atalk_imagewriter, mac_print_title);
    // machine.appletalk.printer: the printer on this machine's link (it was
    // appletalk.imagewriter, which resolves until the path migration)
    struct object *link = atalk_conn_attach_object(cfg->atalk, machine_object());
    struct object *node = iw_printer_object(cfg->atalk_imagewriter);
    if (link && node) {
        machine_node_move(node, link, "printer");
        machine_part_object(cfg, cp, node);
    } else {
        machine_part_obj(cfg, cp, "atalk_imagewriter", iw_printer_checkpoint_part, part_load_iw_printer,
                         cfg->atalk_imagewriter);
    }
}

static void part_save_irq(void *obj, checkpoint_t *cp) {
    const config_t *cfg = obj;
    system_write_checkpoint_data(cp, &cfg->rt.irq, sizeof(cfg->rt.irq));
}

// The machine's interrupt state, loaded over the state as built.
static void part_load_irq(void *obj, checkpoint_t *cp) {
    config_t *cfg = obj;
    system_read_checkpoint_data(cp, &cfg->rt.irq, sizeof(cfg->rt.irq));
}

static const object_life_t irq_router_life = {.save = part_save_irq, .load = part_load_irq};

static const class_desc_t irq_router_class = {
    .name = "irq_router",
    .role = "interrupt_router",
    .doc = "The board's interrupt router: each source's level, folded into the CPU's priority level",
    .life = &irq_router_life,
};

void machine_part_irq(config_t *cfg, checkpoint_t *cp) {
    cfg->irq_router_object = object_attach_new(machine_object(), &irq_router_class, cfg, "interrupt_router", NULL, 0);
    if (!cfg->irq_router_object) {
        machine_part_obj(cfg, cp, "machine.interrupt_router", part_save_irq, part_load_irq, cfg);
        return;
    }
    machine_part_object(cfg, cp, cfg->irq_router_object); // destroyed with the machine (system.c)
}

// What a restored PMMU and its VIAs need once they are loaded.
typedef struct {
    config_t *cfg;
    mmu_state_t *mmu;
    via_t *pre, *post;
} pmmu_restored_t;

// The PMMU's registers, loaded over the PMMU as built.
static void part_load_mmu(void *obj, checkpoint_t *cp) {
    mmu_checkpoint_restore((mmu_state_t *)obj, cp);
}

// The loaded PMMU, then the VIAs' outputs, in either order and with no TLB
// invalidate: nothing a build does fills the fast-path arrays (the page
// table is resolved from the claims as the guest touches it), so there is
// no identity entry for the restored tables to contradict.
static void pmmu_restored(void *ctx) {
    const pmmu_restored_t *r = ctx;
    // Set both, always together: the fault hook runs on the map's PMMU and
    // the 68030 bus-error path reads cpu->mmu (asserted equal there).
    memory_map_set_pmmu(r->cfg->memory_map, r->mmu);
    cpu_attach_mmu(r->cfg->cpu, r->mmu);
    via_redrive_outputs(r->pre);
    if (r->post)
        via_redrive_outputs(r->post);
}

void machine_part_pmmu(config_t *cfg, checkpoint_t *cp, mmu_state_t *mmu, via_t *pre, via_t *post) {
    machine_part_obj(cfg, cp, "machine.cpu.mmu", part_save_mmu, part_load_mmu, mmu);
    const pmmu_restored_t r = {cfg, mmu, pre, post};
    machine_part_restored_copy(cfg, cp, pmmu_restored, &r, sizeof r);
}

MACHINE_PART_SAVE(mac_checkpoint_save_images, config_t)

// The image list, loaded over the (empty) one a build has.
static void part_load_images(void *obj, checkpoint_t *cp) {
    mac_checkpoint_restore_images((config_t *)obj, cp);
}

void machine_part_images(config_t *cfg, checkpoint_t *cp) {
    machine_part_obj(cfg, cp, "images", mac_checkpoint_save_images_part, part_load_images, cfg);
}

// Register cfg->adb (see the header).
void machine_part_adb(config_t *cfg, checkpoint_t *cp, bool transceiver) {
    // A companion's bus (Egret, Cuda) is registered with the companion
    // (machine_part_companion)
    if (transceiver)
        machine_part_object(cfg, cp, adb_attach_object(cfg->adb, machine_object(), "adb_transceiver"));
}

// Register a companion's node, and the machine's ADB bus under it (see the header).
void machine_part_companion(config_t *cfg, checkpoint_t *cp, struct object *node) {
    machine_part_object(cfg, cp, node);
    if (cfg->adb)
        machine_part_object(cfg, cp, adb_attach_bus(cfg->adb, node));
}

// Register a SCSI controller chip on its bus (see the header).
void machine_part_scsi_chip(config_t *cfg, checkpoint_t *cp, scsi_t *bus, const char *chip, machine_part_save_fn save,
                            machine_part_load_fn load, void *obj) {
    struct object *ctl = scsi_object(bus);
    scsi_set_controller_class(bus, chip);
    // The bus's block is the bus node's, the chip's the controller node's
    machine_part_rekey(cfg, ctl, scsi_bus_object(bus));
    machine_part_node(cfg, cp, ctl, save, load, obj);
}

// machine.board for a family whose board block takes the config (see the header).
struct object *machine_board_node(config_t *cfg, const class_desc_t *cls) {
    if (!cfg->board_object)
        cfg->board_object = object_attach_new(machine_object(), cls, cfg, "board", NULL, 0);
    return cfg->board_object;
}

// A chip node the shared code does not make (see the header).
struct object *machine_chip_node(config_t *cfg, struct object *parent, const class_desc_t *cls, void *chip,
                                 const char *name) {
    if (!parent)
        return NULL;
    for (int i = 0; i < (int)(sizeof cfg->node_owned / sizeof cfg->node_owned[0]); i++)
        if (!cfg->node_owned[i]) {
            cfg->node_owned[i] = object_new(cls, chip, name);
            if (cfg->node_owned[i]) {
                object_set_owned_elsewhere(cfg->node_owned[i]); // the machine deletes it
                object_attach(parent, cfg->node_owned[i]);
            }
            return cfg->node_owned[i];
        }
    GS_ASSERTF(false, "machine_chip_node: too many nodes");
    return NULL;
}

// Entry `index` of an indexed node.
static struct object *machine_indexed_get(struct object *self, int index) {
    struct machine_indexed *x = object_data(self);
    if (!x || index < 0 || index >= (int)(sizeof x->entry / sizeof x->entry[0]))
        return NULL;
    return x->entry[index];
}

// What an indexed node's entries are: any chip's node.
static const class_desc_t machine_indexed_entry_class = {
    .name = "node",
    .doc = "A chip's node",
};

static const collection_desc_t machine_indexed_entries = {
    .entry = &machine_indexed_entry_class,
    .by_index = {.get = machine_indexed_get, .slots = 4},
};

static const member_t machine_indexed_members[] = {
    OBJ_ENTRIES(&machine_indexed_entries, NULL),
};

static const class_desc_t machine_indexed_class = {
    .name = "indexed",
    .doc = "Nodes of one role, by index",
    .members = machine_indexed_members,
    .n_members = 1,
};

// The indexed node `name` under `parent` (see the header).
struct object *machine_indexed_node(config_t *cfg, struct object *parent, const char *name) {
    if (!parent)
        return NULL;
    for (int i = 0; i < (int)(sizeof cfg->node_owned / sizeof cfg->node_owned[0]); i++) {
        struct object *o = cfg->node_owned[i];
        if (o && object_class(o) == &machine_indexed_class && object_parent(o) == parent &&
            strcmp(object_name(o), name) == 0)
            return o;
    }
    GS_ASSERTF(cfg->n_indexed < (int)(sizeof cfg->indexed / sizeof cfg->indexed[0]), "too many indexed nodes");
    return machine_chip_node(cfg, parent, &machine_indexed_class, &cfg->indexed[cfg->n_indexed++], name);
}

// Move a node to an entry of an indexed node (see the header).
void machine_indexed_put(config_t *cfg, struct object *parent, const char *name, int index, struct object *node) {
    struct object *coll = machine_indexed_node(cfg, parent, name);
    struct machine_indexed *x = coll ? object_data(coll) : NULL;
    if (!x || !node || index < 0 || index >= (int)(sizeof x->entry / sizeof x->entry[0]))
        return;
    struct object *old_parent = object_parent(node);
    const char *old_name = object_name(node);
    if (old_parent && old_name)
        object_forward(old_parent, old_name, node);
    if (old_parent)
        object_detach(node);
    object_set_owned_elsewhere(node); // its maker still deletes it
    x->entry[index] = node;
    object_set_logical_parent(node, coll, NULL, index, NULL);
}

// An indexed node's entry (see the header).
struct object *machine_indexed_entry(config_t *cfg, struct object *parent, const char *name, int index) {
    struct object *coll = machine_indexed_node(cfg, parent, name);
    return coll ? machine_indexed_get(coll, index) : NULL;
}

// A chip node made as an indexed entry (see the header).
struct object *machine_indexed_chip(config_t *cfg, struct object *parent, const char *name, int index,
                                    const class_desc_t *cls, void *chip) {
    if (!parent)
        return NULL;
    for (int i = 0; i < (int)(sizeof cfg->node_owned / sizeof cfg->node_owned[0]); i++)
        if (!cfg->node_owned[i]) {
            cfg->node_owned[i] = object_new(cls, chip, name);
            machine_indexed_put(cfg, parent, name, index, cfg->node_owned[i]);
            return cfg->node_owned[i];
        }
    GS_ASSERTF(false, "machine_indexed_chip: too many nodes");
    return NULL;
}

// Move a node the shared code made to its canonical place (see the header).
void machine_node_move(struct object *node, struct object *parent, const char *name) {
    if (!node || !parent)
        return;
    struct object *old_parent = object_parent(node);
    const char *old_name = object_name(node);
    object_detach(node);
    if (name)
        object_set_name(node, name);
    object_set_owned_elsewhere(node); // its maker still deletes it
    object_attach(parent, node);
    if (old_parent && old_name && (old_parent != parent || (name && strcmp(name, old_name) != 0)))
        object_forward(old_parent, old_name, node);
}
