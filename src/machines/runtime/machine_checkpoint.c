// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_checkpoint.c — the checkpoint parts every family shares.  See the
// header.

#include "machine_checkpoint.h"
#include "machine_build.h"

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

#include <string.h>

// The shared part-save adapters (machine_checkpoint.h): one typed call each,
// for the chips whose class does not carry its own lifecycle yet.
MACHINE_PART_SAVE_EXTERN(scc, scc_checkpoint, scc_t)
MACHINE_PART_LOAD_EXTERN(scc, scc_load, scc_t)
MACHINE_PART_LOAD_EXTERN(via, via_load, via_t)
MACHINE_PART_SAVE_EXTERN(asc, asc_checkpoint, asc_t)
MACHINE_PART_LOAD_EXTERN(asc, asc_load, asc_t)
MACHINE_PART_SAVE_EXTERN(sound, sound_checkpoint, sound_t)
MACHINE_PART_LOAD_EXTERN(sound, sound_load, sound_t)
MACHINE_PART_SAVE_EXTERN(mmu, mmu_checkpoint_save, mmu_state_t)
MACHINE_PART_SAVE_EXTERN(scsi96, scsi_53c96_checkpoint, scsi_53c96_t)
MACHINE_PART_LOAD_EXTERN(scsi96, scsi_53c96_load, scsi_53c96_t)
MACHINE_PART_SAVE_EXTERN(sonic, sonic_checkpoint, sonic_t)
MACHINE_PART_LOAD_EXTERN(sonic, sonic_load, sonic_t)
MACHINE_PART_SAVE_EXTERN(dbdma, dbdma_checkpoint, dbdma_t)
MACHINE_PART_LOAD_EXTERN(dbdma, dbdma_load, dbdma_t)
MACHINE_PART_SAVE_EXTERN(mesh, mesh_checkpoint, mesh_t)
MACHINE_PART_LOAD_EXTERN(mesh, mesh_load, mesh_t)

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

// HSKi reaches the SCC's /CTS uninverted (Guide to the Macintosh Family
// Hardware, 2nd ed., Table 10-1): a ready printer holds its DTR high, so
// /CTS reads high -- RR0's CTS bit clear.  The Lisa wires Serial A's DSR to
// /SYNC itself (lisa.c) and has no handshake on Serial B.
static const iw_port_wiring_t mac_printer_wiring[2] = {
    {true, SCC_PIN_CTS, false},
    {true, SCC_PIN_CTS, false}
};
static const iw_port_wiring_t lisa_printer_wiring[2] = {
    {false, SCC_PIN_SYNC, true },
    {false, SCC_PIN_CTS,  false}
};

void machine_serial_children(struct object_emit *e, bool lisa) {
    object_emit_child(e, "appletalk", &atalk_link_class, NULL);
    iw_printer_params_t pp = {.network = false};
    memcpy(pp.wiring, lisa ? lisa_printer_wiring : mac_printer_wiring, sizeof pp.wiring);
    object_emit_child(e, "printer", &iw_printer_class, &pp);
}

void machine_serial_connect(config_t *cfg, struct object *machine, scc_t *scc, bool lisa) {
    atalk_conn_t *link = machine_built_child(cfg, machine, "appletalk");
    iw_printer_t *printer = machine_built_child(cfg, machine, "printer");
    iw_printer_t *net_printer =
        link ? machine_built_child(cfg, atalk_conn_attach_object(link, machine), "printer") : NULL;
    atalk_conn_set_scc(link, scc);
    cfg->imagewriter = printer;
    cfg->atalk_imagewriter = net_printer;
    if (!lisa) {
        iw_printer_set_title_source(printer, mac_print_title);
        iw_printer_set_title_source(net_printer, mac_print_title);
    }
    iw_printer_connect(printer, scc);
    // A fresh boot plugs in the configuration's printer (a restore keeps the
    // checkpoint's): on the port AppleTalk leaves free -- the modem port while
    // it is active, else the printer port; the Lisa's Serial A
    const char *choice = machine_build_checkpoint() ? NULL : machine_build_opts_option(&cfg->build_opts, "imagewriter");
    if (printer && choice && strcmp(choice, "none") != 0) {
        const char *atalk = machine_build_opts_option(&cfg->build_opts, "appletalk");
        bool atalk_active = !atalk || strcmp(atalk, "inactive") != 0;
        iw_connection_t conn = (lisa || atalk_active) ? IW_CONN_SERIAL_A : IW_CONN_SERIAL_B;
        iw_model_t model = strcmp(choice, "imagewriter") == 0 ? IW_MODEL_IW1 : IW_MODEL_IW2;
        iw_printer_install(printer, model, conn);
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

// Built by the engine (machine_build.h): the board's router (its state is
// the config's, cfg->rt); system_destroy deletes the node.
static void *irq_router_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    cfg->irq_router_object = self;
    return cfg;
}
static void irq_router_build_destroy(void *state, struct config *cfg) {
    (void)state;
    cfg->irq_router_object = NULL; // the engine deletes the node
}
static const object_build_ops_t irq_router_build = {.construct = irq_router_build_construct,
                                                    .destroy = irq_router_build_destroy};

const class_desc_t irq_router_class = {
    .build = &irq_router_build,
    .name = "irq_router",
    .role = "interrupt_router",
    .doc = "The board's interrupt router: each source's level, folded into the CPU's priority level",
    .life = &irq_router_life,
};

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
    machine_part_blocks(cfg, cp, mac_checkpoint_save_images_part, part_load_images, cfg);
}

// Register cfg->adb (see the header).
void machine_part_adb(config_t *cfg, checkpoint_t *cp, bool transceiver) {
    // A companion's bus (Egret, Cuda) is registered with the companion
    // (machine_part_companion)
    if (transceiver)
        machine_part_object(cfg, cp, adb_attach_object(cfg->adb, machine_object(), "adb_transceiver"));
}

// Built by the engine (machine_build.h): the transceiver and its bus, whose
// block is the bus node's.  The board connects its VIA (adb_set_via).
static void *adb_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    adb_t *adb = adb_init(NULL, cfg->scheduler);
    struct object *bus = adb ? adb_attach_object(adb, object_parent(self), object_name(self)) : NULL;
    if (!bus) {
        adb_delete(adb);
        return NULL;
    }
    machine_part_object(cfg, machine_build_checkpoint(), bus);
    return adb;
}
static void adb_build_destroy(void *state, struct config *cfg) {
    if (cfg->adb == state)
        cfg->adb = NULL;
    adb_delete(state);
}
const object_build_ops_t machine_adb_build_ops = {.construct = adb_build_construct, .destroy = adb_build_destroy};

// Built by the engine (machine_build.h): the sound block, its block keyed by
// its node (machine.sound).  The board connects its VIA and its interrupt.
static void *asc_build_construct(struct object *self, const void *params, struct config *cfg) {
    const asc_params_t *p = params;
    asc_t *asc = asc_init(cfg->scheduler);
    if (!asc)
        return NULL;
    if (p->version)
        asc_set_version(asc, p->version);
    if (p->fifo_only)
        asc_set_fifo_only(asc); // no wavetable, always draining
    asc_set_mix(asc, p->mix); // the board's speaker fold (not checkpointed)
    machine_part_node(cfg, machine_build_checkpoint(), self, part_save_asc, part_load_asc, asc);
    return asc;
}
static void asc_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    asc_delete(state);
}
const object_build_ops_t machine_asc_build_ops = {.construct = asc_build_construct, .destroy = asc_build_destroy};

// Built by the engine (machine_build.h): the companion, with the ADB bus it
// services as its child (its block keyed under the companion's node).  Its
// board connects it to VIA1 and the RTC (egret_connect, cuda_connect).
static void *companion_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_companion_params_t *p = params;
    adb_t *adb = p->adb ? adb_init(NULL, cfg->scheduler) : NULL;
    if (p->adb && !adb)
        return NULL;
    void *chip = p->cuda ? (void *)cuda_init(NULL, NULL, adb, cfg->scheduler, p->mode3_clock)
                         : (void *)egret_init(NULL, NULL, adb, cfg->scheduler);
    if (!chip) {
        adb_delete(adb);
        return NULL;
    }
    if (p->cuda)
        cuda_attach_object(chip, object_parent(self));
    else
        egret_attach_object(chip, object_parent(self));
    if (adb)
        machine_part_object(cfg, machine_build_checkpoint(), adb_attach_bus(adb, self));
    return chip;
}
// The companion goes before the ADB bus it services
static void cuda_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_t *adb = cuda_adb(state);
    cuda_delete(state);
    adb_delete(adb);
}
static void egret_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_t *adb = egret_adb(state);
    egret_delete(state);
    adb_delete(adb);
}
const object_build_ops_t machine_cuda_build_ops = {.construct = companion_build_construct,
                                                   .destroy = cuda_build_destroy};
const object_build_ops_t machine_egret_build_ops = {.construct = companion_build_construct,
                                                    .destroy = egret_build_destroy};

// Built by the engine (machine_build.h): an IOP, the SWIM IOP with the ADB
// bus it services as its child.  Its board connects its interrupt
// (iop_set_irq) and the chip behind its bypass window.
static void *iop_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_iop_params_t *p = params;
    iop_t *iop = iop_init(p->kind, NULL, NULL, cfg->scheduler);
    if (!iop)
        return NULL;
    iop_attach_object(iop, object_parent(self));
    if (p->adb) {
        adb_t *adb = adb_init(NULL, cfg->scheduler);
        if (!adb) {
            iop_delete(iop);
            return NULL;
        }
        iop_swim_attach_adb(iop, adb); // ADB is driven through IOP slot 3
        machine_part_object(cfg, machine_build_checkpoint(), adb_attach_bus(adb, self));
    }
    return iop;
}
// The IOP goes before the ADB bus it services
static void iop_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_t *adb = iop_adb(state);
    iop_delete(state);
    adb_delete(adb);
}
const object_build_ops_t machine_iop_build_ops = {.construct = iop_build_construct, .destroy = iop_build_destroy};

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

// machine.board as the engine builds it (see the header).
static void *board_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    cfg->board_object = self;
    return cfg;
}
static void board_build_destroy(void *state, struct config *cfg) {
    (void)state;
    cfg->board_object = NULL; // the engine deletes the node
}
const object_build_ops_t machine_board_build_ops = {.construct = board_build_construct, .destroy = board_build_destroy};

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
    if (object_parent(node))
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
    object_detach(node);
    if (name)
        object_set_name(node, name);
    object_set_owned_elsewhere(node); // its maker still deletes it
    object_attach(parent, node);
}

// Built by the engine (machine_build.h): a bus named by its node, with its
// configured CD-ROM drives, and its 5380 when the board has one.
// A bus's checkpoint block, where its node's class does not carry it (a card's
// bus, a 53C96's): the bus and its drives.
MACHINE_PART_SAVE(scsi_checkpoint, scsi_t)
static void scsi_load_part(void *obj, checkpoint_t *cp) {
    scsi_load((scsi_t *)obj, cp);
}

static void *scsi_bus_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_scsi_params_t *p = params;
    scsi_t *bus = machine_scsi_bus_init(cfg, p->bus_id ? p->bus_id : object_name(self));
    if (!bus)
        return NULL;
    if (p->ncr5380)
        scsi_5380_attach(bus);
    else if (p->ncr53c96_hz) {
        // The 53C96 is the protocol front-end driving the bus through the
        // external-initiator API: its block is the bus node's, the bus's
        // own the `bus` node's (machine_part_scsi_chip)
        scsi_53c96_t *chip = scsi_53c96_init(cfg->scheduler, p->ncr53c96_hz);
        if (!chip) {
            scsi_delete(bus);
            return NULL;
        }
        scsi_set_controller(bus, chip);
        checkpoint_t *cp = machine_build_checkpoint();
        machine_part_node(cfg, cp, scsi_bus_object(bus), scsi_checkpoint_part, scsi_load_part, bus);
        machine_part_scsi_chip(cfg, cp, bus, "ncr53c96", part_save_scsi96, part_load_scsi96, chip);
        scsi_53c96_attach_bus(chip, bus);
        if (p->bus_master)
            scsi_53c96_set_bus_master(chip, true);
    } else if (p->mesh) {
        // MESH, the same way: its block is the bus node's
        mesh_t *chip = mesh_init(cfg->scheduler);
        if (!chip) {
            scsi_delete(bus);
            return NULL;
        }
        scsi_set_controller(bus, chip);
        checkpoint_t *cp = machine_build_checkpoint();
        machine_part_node(cfg, cp, scsi_bus_object(bus), scsi_checkpoint_part, scsi_load_part, bus);
        machine_part_scsi_chip(cfg, cp, bus, "mesh", part_save_mesh, part_load_mesh, chip);
        mesh_attach_bus(chip, bus);
    }
    return bus;
}
static void scsi_bus_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    // The chip goes before the bus it drives
    void *chip = scsi_controller(state);
    const class_desc_t *ctl = object_class(scsi_object(state));
    if (chip && ctl && strcmp(ctl->name, "mesh") == 0)
        mesh_delete(chip);
    else
        scsi_53c96_delete(chip);
    scsi_delete(state);
}
const object_build_ops_t machine_scsi_build_ops = {.construct = scsi_bus_build_construct,
                                                   .destroy = scsi_bus_build_destroy};
