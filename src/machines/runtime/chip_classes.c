// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// chip_classes.c
// See chip_classes.h: the shared chips' classes and build operations, the
// serial peripherals every family builds, and the connection recipes.

#include "chip_classes.h"

#include "adb.h"
#include "adb_transceiver.h"
#include "appletalk.h"
#include "asc.h"
#include "consistency.h" // line_connect_watched
#include "cpu.h"
#include "cuda.h"
#include "debug.h"
#include "description.h"
#include "egret.h"
#include "iop.h"
#include "iw_printer.h"
#include "machine_build.h"
#include "macroman.h"
#include "memory.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "sound.h"
#include "system.h"
#include "system_internal.h"
#include "via.h"

#include <stdlib.h>
#include <string.h>

#include "checkpoint.h"
#include "dbdma.h"
#include "mace.h"
#include "machine.h"
#include "object.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_mesh.h"

// === dbdma ==================================================================

static void dbdma_life_save(void *self, checkpoint_t *cp) {
    dbdma_checkpoint((dbdma_t *)self, cp);
}
static void dbdma_life_load(void *self, checkpoint_t *cp) {
    dbdma_load((dbdma_t *)self, cp);
}
// On its board's /RESET: every channel's registers to power-on.
static void dbdma_life_reset(void *self) {
    dbdma_reset((dbdma_t *)self);
}
static const object_life_t dbdma_life = {.save = dbdma_life_save, .load = dbdma_life_load, .reset = dbdma_life_reset};

const class_desc_t dbdma_class = {
    .life = &dbdma_life,
    .name = "dbdma",
    .doc = "A DBDMA engine: its channel register blocks",
};

// === mace ===================================================================

static void mace_life_save(void *self, checkpoint_t *cp) {
    mace_checkpoint((const mace_t *)self, cp);
}
static void mace_life_load(void *self, checkpoint_t *cp) {
    mace_restore((mace_t *)self, cp);
}
static const object_life_t mace_life = {.save = mace_life_save, .load = mace_life_load};

// The receive and transmit engines, where the board paces them (each saved)
static const event_decl_t mace_events[] = {
    {"rx", true },
    {"tx", true },
    {NULL, false}
};

const class_desc_t mace_class = {
    .events = mace_events,
    .life = &mace_life,
    .name = "mace",
    .role = "ethernet",
    .doc = "The MACE Ethernet controller",
};

// === ncr53c96 ===============================================================

// On every board that has one the chip is on /RESET: its configuration and
// FIFO clear, then the bus it drives is reset.
static void ncr53c96_life_reset(void *self) {
    scsi_53c96_reset((scsi_53c96_t *)self);
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_reset_pin(bus);
}
// The bus it drives (its targets, the selection), then the chip: one block,
// as the 5380's holds its bus.  A chip with no bus saves itself alone.
static void ncr53c96_life_save(void *self, checkpoint_t *cp) {
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_checkpoint(bus, cp);
    scsi_53c96_checkpoint((scsi_53c96_t *)self, cp);
}
static void ncr53c96_life_load(void *self, checkpoint_t *cp) {
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_load(bus, cp);
    scsi_53c96_load((scsi_53c96_t *)self, cp);
}
static const object_life_t ncr53c96_life = {
    .save = ncr53c96_life_save, .load = ncr53c96_life_load, .reset = ncr53c96_life_reset};

const class_desc_t ncr53c96_class = {
    .life = &ncr53c96_life,
    .name = "ncr53c96",
    .role = "scsi_controller",
    .doc = "The NCR 53C9x SCSI controller and the bus it drives",
};

// === mesh ===================================================================

// The node's data is the mesh_t: its block is the bus it drives and then the
// chip, as a 5380's holds its bus.  The cell and its bus are on the board's
// /RESET net.
static void mesh_life_save(void *self, checkpoint_t *cp) {
    mesh_t *m = self;
    if (m->bus)
        scsi_checkpoint(m->bus, cp);
    mesh_checkpoint(m, cp);
}
static void mesh_life_load(void *self, checkpoint_t *cp) {
    mesh_t *m = self;
    if (m->bus)
        scsi_load(m->bus, cp);
    mesh_load(m, cp);
}
static void mesh_life_reset(void *self) {
    mesh_t *m = self;
    mesh_reset(m); // the cell, then the bus it drives
    if (m->bus)
        scsi_reset_pin(m->bus);
}
static const object_life_t mesh_life = {.save = mesh_life_save, .load = mesh_life_load, .reset = mesh_life_reset};

const class_desc_t mesh_class = {
    .life = &mesh_life,
    .name = "mesh",
    .role = "scsi_controller",
    .doc = "The MESH SCSI controller cell and the bus it drives",
};

// === i2c_bus ================================================================

// A bus with no state of its own: the node is its data.
static void *i2c_bus_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    (void)cfg;
    return self;
}
static const object_build_ops_t i2c_bus_build = {.construct = i2c_bus_construct};

const class_desc_t i2c_bus_class = {
    .build = &i2c_bus_build,
    .name = "i2c_bus",
    .doc = "Cuda's I2C bus: the node its targets hang under",
};

// === The serial peripherals ==================================================

// A Macintosh print job's title: the foreground application's name, the
// Pascal string in the low-memory global CurApName ($910, 32 bytes).
static bool mac_print_title(char *out, size_t cap) {
    uint8_t name[32];
    for (uint32_t i = 0; i < sizeof(name); i++)
        name[i] = memory_debug_read_uint8(debug_mac_xlate(0x910 + i)); // the Macintosh world's view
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
        link ? machine_built_child(cfg, atalk_conn_attach_object(NULL, link, machine), "printer") : NULL;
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

// === Shared chips' build operations ==========================================

// Built by the engine (machine_build.h): the transceiver and its bus, whose
// block is the bus node's (its class's).  The board connects it to VIA1
// (machine_connect_adb_via1).
static void *adb_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    adb_t *adb = adb_init(cfg->scheduler);
    adb_xcvr_t *x = adb ? adb_xcvr_init(adb, cfg->scheduler) : NULL;
    struct object *node = x ? adb_xcvr_attach_object(self, x, object_parent(self), object_name(self)) : NULL;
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
    const asc_params_t *p = params;
    asc_t *asc = asc_init(self, cfg->scheduler);
    if (!asc)
        return NULL;
    if (p->version)
        asc_set_version(asc, p->version);
    if (p->fifo_only)
        asc_set_fifo_only(asc); // no wavetable, always draining
    if (p->easc)
        asc_set_easc(asc); // the Enhanced ASC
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
    PARAM_FIELD(asc_params_t, easc, PARAM_BOOL, "easc"),
};
const object_build_ops_t machine_asc_build_ops = {PARAM_FIELDS(asc_fields), .construct = asc_build_construct,
                                                  .destroy = asc_build_destroy, .made = asc_build_made,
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
        cuda_attach_object(self, chip, object_parent(self));
    else
        egret_attach_object(self, chip, object_parent(self));
    if (adb)
        adb_attach_bus(adb, self); // its block is the bus node's
    return chip;
}
// A chip with an optional ADB bus as its child (Cuda, Egret, the SWIM IOP):
// how to reach its bus, the bus's data pulse into it, and its delete.  The
// chip goes before the ADB bus it services; new data on the bus starts the
// chip's auto-poll.
typedef struct adb_host_ops {
    adb_t *(*adb)(void *chip);
    void (*data_in)(void *chip, uint32_t word);
    void (*del)(void *chip);
} adb_host_ops_t;
#define ADB_HOST_OPS(name, T, adb_fn, data_in_fn, delete_fn)                                                           \
    static adb_t *name##_host_adb(void *chip) {                                                                        \
        return adb_fn((T *)chip);                                                                                      \
    }                                                                                                                  \
    static void name##_host_delete(void *chip) {                                                                       \
        delete_fn((T *)chip);                                                                                          \
    }                                                                                                                  \
    static const adb_host_ops_t name##_host = {                                                                        \
        .adb = name##_host_adb, .data_in = data_in_fn, .del = name##_host_delete};
ADB_HOST_OPS(cuda, cuda_t, cuda_adb, cuda_adb_data_in, cuda_delete)
ADB_HOST_OPS(egret, egret_t, egret_adb, egret_adb_data_in, egret_delete)
ADB_HOST_OPS(iop, iop_t, iop_adb, iop_swim_adb_data_in, iop_delete)

static void adb_host_destroy(const adb_host_ops_t *h, void *chip) {
    adb_t *adb = h->adb(chip);
    h->del(chip);
    adb_delete(adb);
}
static void adb_host_connect(const adb_host_ops_t *h, struct object *self, struct config *cfg) {
    void *chip = machine_built_state(cfg, self);
    if (h->adb(chip))
        pulse_connect(adb_data(h->adb(chip)), h->data_in, chip);
}

static void cuda_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_host_destroy(&cuda_host, state);
}
static void egret_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_host_destroy(&egret_host, state);
}
static void cuda_build_connect(struct object *self, struct config *cfg) {
    adb_host_connect(&cuda_host, self, cfg);
}
static void egret_build_connect(struct object *self, struct config *cfg) {
    adb_host_connect(&egret_host, self, cfg);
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
    iop_attach_object(self, iop, object_parent(self));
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
static void iop_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    adb_host_destroy(&iop_host, state);
}
static void iop_build_connect(struct object *self, struct config *cfg) {
    adb_host_connect(&iop_host, self, cfg);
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
    scsi_t *bus = machine_scsi_bus_init(self, cfg, object_name(self), p->own_node);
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
    // says which chip the construct made (a 5380 goes with its bus)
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
