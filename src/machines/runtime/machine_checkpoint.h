// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_checkpoint.h
// The checkpoint parts every machine family has (machine_parts.h).
//
// A family registers each part right after the constructor that reads its
// block on a restore, so a checkpoint's order is the family's construction
// order by construction.  The save functions below write the devices every
// family shares; a family's own blocks use family-local save functions.

#ifndef GS_MACHINES_RUNTIME_MACHINE_CHECKPOINT_H
#define GS_MACHINES_RUNTIME_MACHINE_CHECKPOINT_H

#include "checkpoint.h"
#include "common.h"
#include "machine_parts.h"

struct config;
struct mmu_state;
struct via;

// Part-save functions: `obj` is the device the part names.
void part_save_scc(void *obj, checkpoint_t *cp); // scc_t
void part_load_scc(void *obj, checkpoint_t *cp); // scc_t
void part_load_via(void *obj, checkpoint_t *cp); // via_t
void part_save_asc(void *obj, checkpoint_t *cp); // asc_t
void part_load_asc(void *obj, checkpoint_t *cp); // asc_t
void part_save_sound(void *obj, checkpoint_t *cp); // sound_t
void part_load_sound(void *obj, checkpoint_t *cp); // sound_t
void part_save_mmu(void *obj, checkpoint_t *cp); // mmu_state_t (the 68030 PMMU)
void part_save_scsi96(void *obj, checkpoint_t *cp); // scsi_53c96_t
void part_load_scsi96(void *obj, checkpoint_t *cp); // scsi_53c96_t
void part_save_sonic(void *obj, checkpoint_t *cp); // sonic_t
void part_load_sonic(void *obj, checkpoint_t *cp); // sonic_t
void part_save_dbdma(void *obj, checkpoint_t *cp); // dbdma_t (the TNT and Gossamer DBDMA)
void part_load_dbdma(void *obj, checkpoint_t *cp); // dbdma_t
void part_save_mesh(void *obj, checkpoint_t *cp); // mesh_t
void part_load_mesh(void *obj, checkpoint_t *cp); // mesh_t

// The machine's serial peripherals, built by the engine (machine_build.h):
// `appletalk`, its AppleTalk link (with the AppleTalk ImageWriter, its
// `printer`), and `printer`, the ImageWriter for a serial port.  `lisa`: the
// Lisa wires Serial A's ready line itself; the Macs wire the printer's DTR to
// HSKi -> /CTS on both ports.  Emitted after the SCC, so they go first.
struct object_emit;
void machine_serial_children(struct object_emit *e, bool lisa);

// The machine's connect: both to the SCC `scc`, the printers' job titles
// from the Mac's Print Manager, and on a fresh boot the configuration's
// printer plugged into its port.  `machine` is the node they were emitted
// under.
struct scc;
void machine_serial_connect(struct config *cfg, struct object *machine, struct scc *scc, bool lisa);

// The 68030 PMMU, part "mmu": on a restore, re-drive `pre` (the VIA whose
// outputs write the SoA arrays -- the ROM overlay) while the PMMU is still the
// fresh, disabled one, then read the PMMU, invalidate its TLB, bind it to the
// memory map and the CPU, and re-drive `post` (may be NULL); register the
// part.  `pre` goes first because an overlay switch writes identity entries
// for the low pages, which are wrong under guest tables that do not map
// logical 0 to physical 0 (the IIci and IIsi frame buffer is the bottom of
// Bank A); the invalidate after it drops them.
void machine_part_pmmu(struct config *cfg, checkpoint_t *cp, struct mmu_state *mmu, struct via *pre, struct via *post);

// The machine's image list (checkpoint_images.h): read it on a restore,
// before the devices that reference it, and register it.
void machine_part_images(struct config *cfg, checkpoint_t *cp);

// Register the machine's ADB (cfg->adb): a discrete transceiver driven
// through VIA1 is machine.adb_transceiver with its bus, a part keyed by that
// path; a companion's bus (Egret, Cuda, the SWIM IOP) is the part "adb".
void machine_part_adb(struct config *cfg, checkpoint_t *cp, bool transceiver);

// Register a companion chip's node (Egret, Cuda: machine.egret, machine.cuda)
// and the machine's ADB bus under it (machine.<companion>.adb), each a part
// keyed by its path.
struct object;
void machine_part_companion(struct config *cfg, checkpoint_t *cp, struct object *node);

// machine.board of class `cls` with the config as its instance (the family's
// board block takes the config); made on the first call, destroyed with the
// machine.  Its part registers where the family registers it.
struct class_desc;
struct object *machine_board_node(struct config *cfg, const struct class_desc *cls);

// machine.board built by the engine (machine_build.h): emitted with these
// operations under the family's board class, it is the node
// machine_board_node returns, with the config as its instance.  The engine
// deletes it, as it deletes every node it made.
struct object_build_ops;
extern const struct object_build_ops machine_board_build_ops;

// A node `name` of class `cls` for `chip` under `parent`, for a chip whose
// shared code makes no node of its own; destroyed with the machine.
struct object *machine_chip_node(struct config *cfg, struct object *parent, const struct class_desc *cls, void *chip,
                                 const char *name);

// Move `node` (made by the shared code) under `parent`, renamed `name` (NULL
// keeps its name).
void machine_node_move(struct object *node, struct object *parent, const char *name);

// The indexed node `name` under `parent`, made on first use: its entries
// are name[0], name[1], ... (machine_indexed_put).
struct object *machine_indexed_node(struct config *cfg, struct object *parent, const char *name);

// Move `node` to entry `index` of the indexed node `name` under `parent`.
void machine_indexed_put(struct config *cfg, struct object *parent, const char *name, int index, struct object *node);

// Entry `index` of the indexed node `name` under `parent` (NULL when none).
struct object *machine_indexed_entry(struct config *cfg, struct object *parent, const char *name, int index);

// machine_chip_node made as entry `index` of the indexed node `name` under `parent`.
struct object *machine_indexed_chip(struct config *cfg, struct object *parent, const char *name, int index,
                                    const struct class_desc *cls, void *chip);

// Register a SCSI controller chip (`chip`: "ncr53c96", "mesh") on the bus it
// drives: the controller node <bus's node> takes the chip's class and block,
// the bus's block moves to <controller>.bus.  The bus registered already.
struct scsi;
void machine_part_scsi_chip(struct config *cfg, checkpoint_t *cp, struct scsi *bus, const char *chip,
                            machine_part_save_fn save, machine_part_load_fn load, void *obj);

// The board's interrupt router (machine.interrupt_router) as the build
// engine makes it (machine_build.h); no parameters.
struct class_desc;
extern const struct class_desc irq_router_class;

// The ADB transceiver as the build engine makes it (machine_build.h): emitted
// with these operations as an adb_transceiver_class node; no parameters.
struct object_build_ops;
extern const struct object_build_ops machine_adb_build_ops;

// The sound block as the build engine makes it: emitted with these
// operations as `sound`, a node of sound_class_named("asc"), with
// asc_params_t (asc.h).
extern const struct object_build_ops machine_asc_build_ops;

// The system-management companions as the build engine makes them: emitted
// as `cuda` (cuda_object_class, machine_cuda_build_ops) or `egret`
// (egret_object_class, machine_egret_build_ops) with these parameters.  The
// ADB bus it services, when it has one, is its child `adb`.
typedef struct machine_companion_params {
    bool cuda; // a Cuda, else an Egret (the Quadra 900's Caboose is an Egret)
    bool adb; // it services the ADB (the Caboose does not)
    bool mode3_clock; // the Cuda's Mode3Clock tick
} machine_companion_params_t;
extern const struct object_build_ops machine_cuda_build_ops;
extern const struct object_build_ops machine_egret_build_ops;

// The IOPs as the build engine makes them: `scc_iop` (iop_scc_class) and
// `swim_iop` (iop_swim_class), with these parameters; the SWIM IOP's ADB bus
// is its child `adb`.
typedef struct machine_iop_params {
    int kind; // iop_kind_t: SccIopNum or SwimIopNum
    bool adb; // it services the ADB (the SWIM IOP)
} machine_iop_params_t;
extern const struct object_build_ops machine_iop_build_ops;

#endif // GS_MACHINES_RUNTIME_MACHINE_CHECKPOINT_H
