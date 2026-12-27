// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// chip_classes.h
// The classes of chips several families build, each one class however many
// boards carry the chip.  A family builds its object with its own ops
// (object_emit_with: what it hands the chip, and what it keeps around it);
// the class says what the object is and what its block is.

#ifndef CHIP_CLASSES_H
#define CHIP_CLASSES_H

#include <stdbool.h>

struct class_desc;
struct config;
struct object;
struct via;

// The DBDMA engine (Grand Central's, Heathrow's).  The node's data is the
// dbdma_t; its block is the engine's (dbdma_checkpoint).
extern const struct class_desc dbdma_class;

// The MACE Ethernet controller (TNT's, the AV Quadras').  The node's data is
// the mace_t; its block is the core's (mace_checkpoint).
extern const struct class_desc mace_class;

// Cuda's I2C bus (the AV Quadras', Gossamer's): the node its targets hang
// under.  Built by its own ops where the bus has no state of its own (the
// node is its data); a bus with state registers its own block.
extern const struct class_desc i2c_bus_class;

// The NCR 53C9x SCSI controller, on every board that has one.  The node's
// data is the scsi_53c96_t; its block is the bus it drives (when it has one)
// and the chip.  /RESET reaches the bus it drives; a chip with no bus has
// nothing on the net.
extern const struct class_desc ncr53c96_class;

// The MESH SCSI controller cell (Grand Central's, Heathrow's).  The node's
// data is the mesh_t; its block is the bus it drives and the chip.
extern const struct class_desc mesh_class;

// === What every family builds alike ===

// The machine's serial peripherals, built by the engine (machine_build.h):
// `appletalk`, its AppleTalk link (with the AppleTalk ImageWriter, its
// `printer`), and `printer`, the ImageWriter for a serial port.  `lisa`: the
// Lisa wires Serial A's ready line itself; the Macs wire the printer's DTR to
// HSKi -> /CTS on both ports.  Emitted after the SCC, so they go first.
struct object_emit;
void machine_serial_children(struct object_emit *e);

// The machine's connect: both to the SCC `scc`, the printers' job titles
// from the Mac's Print Manager, and on a fresh boot the configuration's
// printer plugged into its port.  `machine` is the node they were emitted
// under.
struct scc;
void machine_serial_connect(struct config *cfg, struct object *machine, struct scc *scc, bool lisa);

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
    bool fw240; // the Cuda is the 341S0060 with firmware 2.40 (cuda_set_firmware_240)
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

// --- Connection recipes, for a family's connect (line.h) -------------------
//
// The same few connections between shared chips recur on every board that
// has them; each recipe makes them all for one pair.  Called only from a
// connect step.
struct rtc;
struct adb_xcvr;
struct cuda;
struct egret;

// The RTC on VIA1 (the transceiver-RTC boards): its data pin on PB0 and its
// 1 Hz output on CA2.  (Its clock, enable and data inputs come from VIA1's
// port B through the board's receiver: rtc_via1_pb_output.)
void machine_connect_rtc_via1(struct rtc *rtc, struct via *via1);

// The ADB transceiver on VIA1 (the II family): its shift-register link and
// its vADBInt line on PB3.  (Its state lines come from VIA1's port B through
// the board's receiver: adb_xcvr_port_b_output.)  And new data on its bus.
void machine_connect_adb_via1(struct adb_xcvr *x, struct via *via1);

// A Cuda or an Egret on VIA1: VIA1's port B and shift register into it,
// TREQ (xcvrSes) onto PB3 and its bytes into the shift register; the Cuda
// also pulls VIA1's shift direction.  It keeps the clock and PRAM in `rtc`.
void machine_connect_cuda_via1(struct cuda *cuda, struct via *via1, struct rtc *rtc);
void machine_connect_egret_via1(struct egret *eg, struct via *via1, struct rtc *rtc);

// For a dry run (object_build_ops_t.made): the nodes a SCSI bus's construct
// makes under its controller node, named relative to the emitter.  `under`:
// the controller's name when the emitter is its parent ("atapi"), NULL when
// the emitter is the controller.  `bus_is_node`: the emitter is the bus
// itself (scsi_init_bus), so only its device[n] bays.
void machine_scsi_made(struct object_emit *e, const char *under, bool bus_is_node);

#endif // CHIP_CLASSES_H
