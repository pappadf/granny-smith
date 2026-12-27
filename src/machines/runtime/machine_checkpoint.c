// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_checkpoint.c — the checkpoint parts every family shares.  See the
// header.

#include "machine_checkpoint.h"
#include "description.h"
#include "machine_build.h"
#include "machine_irq.h"

#include "adb.h"
#include "adb_transceiver.h"
#include "appletalk.h"
#include "asc.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h" // line_connect_watched
#include "cpu.h"
#include "cuda.h"
#include "debug.h"
#include "egret.h"
#include "iop.h"
#include "iw_printer.h"
#include "macroman.h"
#include "memory.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_mesh.h"
#include "sound.h"
#include "system.h"
#include "system_internal.h"
#include "via.h"

#include <string.h>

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

void machine_serial_children(struct object_emit *e) {
    object_emit_child(e, "appletalk", &atalk_link_class, NULL);
    object_emit_child(e, "printer", &iw_printer_class, &(iw_printer_params_t){.network = false});
}

void machine_serial_connect(config_t *cfg, struct object *machine, scc_t *scc, bool lisa) {
    atalk_conn_t *link = machine_built_child(cfg, machine, "appletalk");
    iw_printer_t *printer = machine_built_child(cfg, machine, "printer");
    iw_printer_t *net_printer =
        link ? machine_built_child(cfg, atalk_conn_attach_object(link, machine), "printer") : NULL;
    atalk_conn_set_scc(link, scc);
    if (!lisa) {
        iw_printer_set_title_source(printer, mac_print_title);
        iw_printer_set_title_source(net_printer, mac_print_title);
    }
    // The printer on both SCC ports' cables (scc.h, scc_port_peer_t): its
    // bytes, and per port its present and ready lines into the port's
    // ready input -- HSKi reaches the SCC's /CTS uninverted (Guide to the
    // Macintosh Family Hardware, 2nd ed., Table 10-1): a ready printer holds
    // its DTR high, so /CTS reads high, RR0's CTS bit clear.  The Lisa wires
    // Serial A's DSR to /SYNC, driven not-ready with nothing on the cable
    // (its RS-232 driver holds output until DSR), and has no handshake on
    // Serial B.
    iw_printer_connect(printer, scc);
    if (lisa)
        scc_wire_port_ready(scc, 0, SCC_PIN_SYNC, true, true);
    else
        for (unsigned ch = 0; ch < 2; ch++)
            scc_wire_port_ready(scc, ch, SCC_PIN_CTS, false, false);
    if (printer) {
        scc_set_port_peer(scc, iw_printer_port_peer(), printer);
        for (unsigned ch = 0; ch < 2; ch++) {
            line_connect_watched(cfg, iw_printer_present_line(printer, ch), scc_port_present_in, scc_port_rx(scc, ch),
                                 scc_port_present_copy(scc, ch), "printer -> SCC port present");
            line_connect_watched(cfg, iw_printer_ready_line(printer, ch), scc_port_ready_in, scc_port_rx(scc, ch),
                                 scc_port_ready_copy(scc, ch), "printer -> SCC port ready");
        }
    }
    // The configuration's printer, plugged in on the port AppleTalk leaves
    // free -- the modem port while it is active, else the printer port; the
    // Lisa's Serial A.  A restore's printer block replaces it.
    const char *choice = machine_desc_option(cfg->desc, "imagewriter");
    if (printer && choice && strcmp(choice, "none") != 0) {
        const char *atalk = machine_desc_option(cfg->desc, "appletalk");
        bool atalk_active = !atalk || strcmp(atalk, "inactive") != 0;
        iw_connection_t conn = (lisa || atalk_active) ? IW_CONN_SERIAL_A : IW_CONN_SERIAL_B;
        iw_model_t model = strcmp(choice, "imagewriter") == 0 ? IW_MODEL_IW1 : IW_MODEL_IW2;
        iw_printer_install(printer, model, conn);
    }
}

static void part_save_irq(void *obj, checkpoint_t *cp) {
    const irq_router_t *r = obj;
    system_write_checkpoint_data(cp, &r->irq, sizeof(r->irq));
}

// The machine's interrupt state, loaded over the state as built.
static void part_load_irq(void *obj, checkpoint_t *cp) {
    irq_router_t *r = obj;
    system_read_checkpoint_data(cp, &r->irq, sizeof(r->irq));
}

static const object_life_t irq_router_life = {.save = part_save_irq, .load = part_load_irq};

// `pending` — the raw interrupt-source bitmap the router folds into the
// CPU's level.  The bit meanings are per family (M68K_BOARD_IRQ_* and the
// family equivalents), which is why this is a bitmap and not an enum.
static DEF_GETTER(irq_router_attr_pending) {
    const irq_router_t *r = object_data(self);
    value_t v = val_uint(4, r ? (uint64_t)r->irq : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static const member_t irq_router_members[] = {
    {.kind = MK_ATTR,
     .name = "pending",
     .doc = "Interrupt sources asserted now, one bit per source (bit meanings are per family)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = irq_router_attr_pending}},
};

// Built by the engine (machine_build.h): the board's router, its state its
// own; the board's interrupt sources reach it through cfg->irq_router.  The
// engine deletes the node.
static void *irq_router_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    (void)params;
    irq_router_t *r = calloc(1, sizeof(*r));
    if (r)
        cfg->irq_router = r;
    return r;
}
static void irq_router_build_destroy(void *state, struct config *cfg) {
    if (cfg->irq_router == state)
        cfg->irq_router = NULL;
    free(state);
}
static const object_build_ops_t irq_router_build = {.construct = irq_router_build_construct,
                                                    .destroy = irq_router_build_destroy};

const class_desc_t irq_router_class = {
    .build = &irq_router_build,
    .name = "irq_router",
    .role = "interrupt_router",
    .doc = "The board's interrupt router: each source's level, folded into the CPU's priority level",
    .members = irq_router_members,
    .n_members = sizeof(irq_router_members) / sizeof(irq_router_members[0]),
    .life = &irq_router_life,
};

// Built by the engine (machine_build.h): the transceiver and its bus, whose
// block is the bus node's (its class's).  The board connects it to VIA1
// (machine_connect_adb_via1).
static void *adb_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    adb_t *adb = adb_init(cfg->scheduler);
    adb_xcvr_t *x = adb ? adb_xcvr_init(adb, cfg->scheduler) : NULL;
    struct object *node = x ? adb_xcvr_attach_object(x, object_parent(self), object_name(self)) : NULL;
    if (!node) {
        adb_xcvr_delete(x);
        adb_delete(adb);
        return NULL;
    }
    return x;
}
static void adb_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_t *adb = adb_xcvr_bus(state);
    adb_xcvr_delete(state);
    adb_delete(adb);
}
// The bus node the transceiver's construct makes (adb_xcvr_attach_object)
static void adb_build_made(const void *params, struct object_emit *e) {
    (void)params;
    adb_bus_made(e);
}
const object_build_ops_t machine_adb_build_ops = {
    .construct = adb_build_construct, .destroy = adb_build_destroy, .made = adb_build_made};

// Built by the engine (machine_build.h): the sound block, keyed by its node
// (machine.sound), whose class is the shared sound surface's: its block is
// these operations'.  The board connects its VIA and its interrupt.
static void *asc_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    const asc_params_t *p = params;
    asc_t *asc = asc_init(cfg->scheduler);
    if (!asc)
        return NULL;
    if (p->version)
        asc_set_version(asc, p->version);
    if (p->fifo_only)
        asc_set_fifo_only(asc); // no wavetable, always draining
    asc_set_mix(asc, p->mix); // the board's speaker fold (not checkpointed)
    return asc;
}
static void asc_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    asc_delete(state);
}
static void asc_life_save(void *self, checkpoint_t *cp) {
    asc_checkpoint((asc_t *)self, cp);
}
static void asc_life_load(void *self, checkpoint_t *cp) {
    asc_load((asc_t *)self, cp);
}
// Power-on: the chip's Power On Clear (a FIFO-only chip drains from
// power-on, cancelling first).
static void asc_life_power_on(void *self) {
    asc_power_on((asc_t *)self);
}
static const object_life_t asc_life = {.save = asc_life_save, .load = asc_life_load, .power_on = asc_life_power_on};
// The register view the construct makes under the sound node (asc_made)
static void asc_build_made(const void *params, struct object_emit *e) {
    (void)params;
    asc_made(e);
}
// The sound chip's entry
static const param_field_t asc_fields[] = {
    PARAM_FIELD(asc_params_t, mix, PARAM_INT, "mix"),
    PARAM_FIELD(asc_params_t, version, PARAM_UINT, "version"),
    PARAM_FIELD(asc_params_t, fifo_only, PARAM_BOOL, "fifo_only"),
};
const object_build_ops_t machine_asc_build_ops = {.fields = asc_fields,
                                                  .n_fields = sizeof asc_fields / sizeof asc_fields[0],
                                                  .construct = asc_build_construct,
                                                  .destroy = asc_build_destroy,
                                                  .made = asc_build_made,
                                                  .life = &asc_life};

// Built by the engine (machine_build.h): the companion, with the ADB bus it
// services as its child (its block keyed under the companion's node).  Its
// board connects it to VIA1 and the RTC (machine_connect_cuda_via1,
// machine_connect_egret_via1); its own connect joins it to its bus's data
// pulse.
static void *companion_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_companion_params_t *p = params;
    adb_t *adb = p->adb ? adb_init(cfg->scheduler) : NULL;
    if (p->adb && !adb)
        return NULL;
    void *chip =
        p->cuda ? (void *)cuda_init(adb, cfg->scheduler, p->mode3_clock) : (void *)egret_init(adb, cfg->scheduler);
    if (!chip) {
        adb_delete(adb);
        return NULL;
    }
    if (p->cuda && p->fw240)
        cuda_set_firmware_240(chip);
    if (p->cuda)
        cuda_attach_object(chip, object_parent(self));
    else
        egret_attach_object(chip, object_parent(self));
    if (adb)
        adb_attach_bus(adb, self); // its block is the bus node's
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
// The companion and its bus: new data on the bus starts its auto-poll Talk
static void cuda_build_connect(struct object *self, struct config *cfg) {
    cuda_t *cuda = machine_built_state(cfg, self);
    if (cuda_adb(cuda))
        pulse_connect(adb_data(cuda_adb(cuda)), cuda_adb_data_in, cuda);
}
static void egret_build_connect(struct object *self, struct config *cfg) {
    egret_t *eg = machine_built_state(cfg, self);
    if (egret_adb(eg))
        pulse_connect(adb_data(egret_adb(eg)), egret_adb_data_in, eg);
}
// The bus node a companion with ADB makes under its own
static void companion_build_made(const void *params, struct object_emit *e) {
    if (((const machine_companion_params_t *)params)->adb)
        adb_bus_made(e);
}
// A companion's entry
static const param_field_t cuda_fields[] = {
    PARAM_FIELD(machine_companion_params_t, cuda, PARAM_BOOL, "cuda"),
    PARAM_FIELD(machine_companion_params_t, adb, PARAM_BOOL, "services_adb"),
    PARAM_FIELD(machine_companion_params_t, mode3_clock, PARAM_BOOL, "mode3_clock"),
    PARAM_FIELD(machine_companion_params_t, fw240, PARAM_BOOL, "fw240"),
};
const object_build_ops_t machine_cuda_build_ops = {.fields = cuda_fields,
                                                   .n_fields = sizeof cuda_fields / sizeof cuda_fields[0],
                                                   .construct = companion_build_construct,
                                                   .connect = cuda_build_connect,
                                                   .destroy = cuda_build_destroy,
                                                   .made = companion_build_made};
const object_build_ops_t machine_egret_build_ops = {.fields = cuda_fields,
                                                    .n_fields = sizeof cuda_fields / sizeof cuda_fields[0],
                                                    .construct = companion_build_construct,
                                                    .connect = egret_build_connect,
                                                    .destroy = egret_build_destroy,
                                                    .made = companion_build_made};

// Built by the engine (machine_build.h): an IOP, the SWIM IOP with the ADB
// bus it services as its child.  Its board connects its interrupt (iop_irq)
// and the chip behind its bypass window; its own connect joins it to its
// bus's data pulse.
static void *iop_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_iop_params_t *p = params;
    iop_t *iop = iop_init(p->kind, cfg->scheduler);
    if (!iop)
        return NULL;
    iop_attach_object(iop, object_parent(self));
    if (p->adb) {
        adb_t *adb = adb_init(cfg->scheduler);
        if (!adb) {
            iop_delete(iop);
            return NULL;
        }
        iop_swim_attach_adb(iop, adb); // ADB is driven through IOP slot 3
        adb_attach_bus(adb, self); // its block is the bus node's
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
// The SWIM IOP and its bus: new data on the bus starts its auto-poll
static void iop_build_connect(struct object *self, struct config *cfg) {
    iop_t *iop = machine_built_state(cfg, self);
    if (iop_adb(iop))
        pulse_connect(adb_data(iop_adb(iop)), iop_swim_adb_data_in, iop);
}
// The bus node the SWIM IOP makes under its own
static void iop_build_made(const void *params, struct object_emit *e) {
    if (((const machine_iop_params_t *)params)->adb)
        adb_bus_made(e);
}
// An IOP's entry
static const param_field_t iop_fields[] = {
    PARAM_FIELD(machine_iop_params_t, kind, PARAM_INT, "kind"),
    PARAM_FIELD(machine_iop_params_t, adb, PARAM_BOOL, "services_adb"),
};
const object_build_ops_t machine_iop_build_ops = {.fields = iop_fields,
                                                  .n_fields = sizeof iop_fields / sizeof iop_fields[0],
                                                  .construct = iop_build_construct,
                                                  .connect = iop_build_connect,
                                                  .destroy = iop_build_destroy,
                                                  .made = iop_build_made};

// --- Connection recipes (see the header) -------------------------------------

void machine_connect_rtc_via1(rtc_t *rtc, via_t *via1) {
    via_connect_pin(rtc_data(rtc), via1, 1, 0);
    pulse_connect(rtc_one_hz(rtc), via_ctl_pulse_in, via_ctl(via1, 0, 1));
}

void machine_connect_adb_via1(adb_xcvr_t *x, via_t *via1) {
    *adb_xcvr_host_link(x) = (via_sr_link_t){.ops = &via_sr_link_ops, .peer = via1};
    via_connect_pin(adb_xcvr_int_line(x), via1, 1, 3);
    pulse_connect(adb_data(adb_xcvr_bus(x)), adb_xcvr_data_in, x); // new data on its bus
}

void machine_connect_cuda_via1(cuda_t *cuda, via_t *via1, rtc_t *rtc) {
    port8_connect(via_port(via1, 1), cuda_pb_in, cuda, 0xFF); // every VIA pin is pulled up
    pulse_connect(via_sr_out(via1), cuda_sr_in, cuda);
    via_connect_pin(cuda_treq(cuda), via1, 1, 3);
    pulse_connect(cuda_sr_out(cuda), via_sr_in, via1);
    *cuda_rtc_store(cuda) = (rtc_store_t){.ops = &rtc_store_ops, .peer = rtc};
}

void machine_connect_egret_via1(egret_t *eg, via_t *via1, rtc_t *rtc) {
    port8_connect(via_port(via1, 1), egret_pb_in, eg, 0xFF); // every VIA pin is pulled up
    pulse_connect(via_sr_out(via1), egret_sr_in, eg);
    via_connect_pin(egret_xcvr(eg), via1, 1, 3);
    pulse_connect(egret_sr_out(eg), via_sr_in, via1);
    *egret_rtc_store(eg) = (rtc_store_t){.ops = &rtc_store_ops, .peer = rtc};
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
    .by_index = {.get = machine_indexed_get, .slots = 16},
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
    for (int i = 0; i < cfg->n_indexed; i++) {
        struct object *o = cfg->indexed[i].node;
        if (o && object_parent(o) == parent && strcmp(object_name(o), name) == 0)
            return o;
    }
    if (cfg->n_indexed >= (int)(sizeof cfg->indexed / sizeof cfg->indexed[0])) {
        // A fixed table (system_internal.h): one more indexed node fails the
        // build rather than writing past it
        machine_build_fail("too many indexed nodes");
        return NULL;
    }
    struct machine_indexed *x = &cfg->indexed[cfg->n_indexed++];
    x->node = object_new(&machine_indexed_class, x, name);
    if (x->node) {
        object_set_owned_elsewhere(x->node); // the machine deletes it (machine_indexed_destroy)
        object_attach(parent, x->node);
    }
    return x->node;
}

// Move a node to an entry of an indexed node (see the header).
void machine_indexed_put(config_t *cfg, struct object *parent, const char *name, int index, struct object *node) {
    struct object *coll = machine_indexed_node(cfg, parent, name);
    struct machine_indexed *x = coll ? object_data(coll) : NULL;
    if (!x || !node)
        return;
    if (index < 0 || index >= (int)(sizeof x->entry / sizeof x->entry[0])) {
        machine_build_fail("an indexed entry's index is out of range");
        return;
    }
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
// configured CD-ROM drives, and its 5380 when the board has one.  A 53C96 or
// a MESH that drives the bus takes the controller node (its class's block is
// the bus and the chip).
static void *scsi_bus_build_construct(struct object *self, const void *params, struct config *cfg) {
    const machine_scsi_params_t *p = params;
    // One controller drives the bus: a profile naming two is refused, not
    // read as whichever the chain below tests first
    if ((p->ncr5380 ? 1 : 0) + (p->ncr53c96_hz ? 1 : 0) + (p->mesh ? 1 : 0) > 1) {
        machine_build_fail("a SCSI bus names more than one controller");
        return NULL;
    }
    scsi_t *bus = machine_scsi_bus_init(cfg, object_name(self), p->own_node);
    if (!bus)
        return NULL;
    if (p->ncr5380)
        scsi_5380_attach(bus);
    else if (p->ncr53c96_hz) {
        // The 53C96 is the protocol front-end driving the bus through the
        // external-initiator API: the controller node is the chip's, its
        // block the bus and the chip (ncr53c96_class)
        scsi_53c96_t *chip = scsi_53c96_init(cfg->scheduler, p->ncr53c96_hz);
        if (!chip) {
            scsi_delete(bus);
            return NULL;
        }
        object_set_class(scsi_object(bus), &ncr53c96_class);
        object_set_data(scsi_object(bus), chip); // the node is the chip
        scsi_53c96_attach_bus(chip, bus); // the chip is the bus's parent
        if (p->bus_master)
            scsi_53c96_set_bus_master(chip, true);
    } else if (p->mesh) {
        // MESH, the same way: its block is the bus node's
        mesh_t *chip = mesh_init(cfg->scheduler);
        if (!chip) {
            scsi_delete(bus);
            return NULL;
        }
        object_set_class(scsi_object(bus), &mesh_class);
        object_set_data(scsi_object(bus), chip); // the node is the chip
        mesh_attach_bus(chip, bus); // the chip is the bus's parent
    }
    return bus;
}
static void scsi_bus_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    // The chip goes before the bus it drives: the controller node's class
    // says which chip the construct made (a 5380 bus has neither)
    void *chip = scsi_controller(state);
    const class_desc_t *ctl = object_class(scsi_object(state));
    if (chip && ctl == &mesh_class)
        mesh_delete(chip);
    else if (chip && ctl == &ncr53c96_class)
        scsi_53c96_delete(chip);
    scsi_delete(state);
}
void machine_scsi_made(struct object_emit *e, const char *under, bool bus_is_node) {
    char name[64];
    if (bus_is_node) {
        for (int i = 0; i < 8; i++)
            object_emit_entry(e, "device", i, &scsi_device_class, NULL);
        return;
    }
    if (under)
        object_emit_child(e, under, &scsi_class, NULL);
    snprintf(name, sizeof name, "%s%sbus", under ? under : "", under ? "." : "");
    object_emit_child(e, name, &scsi_bus_class, NULL);
    snprintf(name, sizeof name, "%s%sbus.device", under ? under : "", under ? "." : "");
    for (int i = 0; i < 8; i++)
        object_emit_entry(e, name, i, &scsi_device_class, NULL);
}

// The bus and its device bays, which the bus's construct makes
static void scsi_bus_build_made(const void *params, struct object_emit *e) {
    machine_scsi_made(e, NULL, ((const machine_scsi_params_t *)params)->own_node);
}
// A SCSI bus's entry: what drives it
static const param_field_t scsi_bus_fields[] = {
    PARAM_FIELD(machine_scsi_params_t, ncr5380, PARAM_BOOL, "ncr5380"),
    PARAM_FIELD(machine_scsi_params_t, ncr53c96_hz, PARAM_UINT, "ncr53c96_hz"),
    PARAM_FIELD(machine_scsi_params_t, bus_master, PARAM_BOOL, "bus_master"),
    PARAM_FIELD(machine_scsi_params_t, mesh, PARAM_BOOL, "mesh"),
    PARAM_FIELD(machine_scsi_params_t, own_node, PARAM_BOOL, "own_node"),
};
const object_build_ops_t machine_scsi_build_ops = {.fields = scsi_bus_fields,
                                                   .n_fields = sizeof scsi_bus_fields / sizeof scsi_bus_fields[0],
                                                   .construct = scsi_bus_build_construct,
                                                   .destroy = scsi_bus_build_destroy,
                                                   .made = scsi_bus_build_made};
