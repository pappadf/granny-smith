// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi.h
// Public interface for SCSI controller emulation.

#ifndef SCSI_H
#define SCSI_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "image.h"
#include "memory.h"
#include "reg_port.h"
#include "via.h"

// === Type Definitions ===
struct scsi;
typedef struct scsi scsi_t;

// SCSI bus phase — observable state of the chip's bus phase logic.
// External bus masters (e.g. the IIfx SCSI DMA wrapper) inspect this
// to decide whether to transfer bytes into or out of the chip's data
// register.  The values are the model's own numbering, not the wire's:
// scsi_phase_wire_bits() gives a phase's MSG/C-D/I-O encoding.
typedef enum scsi_phase {
    scsi_bus_free = 0,
    scsi_arbitration,
    scsi_selection,
    scsi_reselection,
    scsi_command,
    scsi_data_in,
    scsi_data_out,
    scsi_status,
    scsi_message_in,
    scsi_message_out
} scsi_phase_t;

// === CD-ROM drive models ===

// What one firmware lineage of CD-ROM drive answers where drives differ.
//
// Apple's drives ran Apple firmware on Sony and Matsushita mechanisms, and the
// firmware generation -- not the speed, not the mechanism -- decides how a
// drive presents itself.  Every drive of a family runs the same command code;
// only these answers change between families.  Everything else a CD-ROM does
// is common to all of them and lives once, in scsi_cdrom.c and scsi_bus.c.
typedef struct scsi_cd_family {
    const char *id; // short name, e.g. "sony-scsi1"
    uint8_t inquiry_version; // INQUIRY byte 2: ANSI version (1 SCSI-1, 2 SCSI-2)
    uint8_t inquiry_format; // INQUIRY byte 3: response data format
    uint8_t inquiry_flags; // INQUIRY byte 7: capability bits (Sync, Linked, ...)
    uint8_t no_medium_asc; // NOT READY additional sense code for an empty bay
    uint8_t no_medium_ascq; // ... and its qualifier
    uint8_t removal_prevented_asc; // ILLEGAL REQUEST code for an eject refused by PREVENT
    uint8_t removal_prevented_ascq; // ... and its qualifier
} scsi_cd_family_t;

// The CD-ROM drive a machine takes: one Apple drive product -- the identity it
// answers INQUIRY with and its logical block size -- on its firmware family.
// Declared by the profile (hw_profile_t.cdrom_drive) or chosen by a storage
// entry's "model", never invented by the code that seats it.
typedef struct scsi_cd_drive {
    const char *id; // configuration name, e.g. "applecd600i"
    const char *name; // Apple's product name, e.g. "AppleCD 600i"
    const char *vendor; // INQUIRY vendor, e.g. "SONY"
    const char *product; // INQUIRY product
    const char *revision; // INQUIRY revision
    uint16_t block_size; // logical block size presented (2048)
    const scsi_cd_family_t *family; // how the firmware answers where families differ
} scsi_cd_drive_t;

// Apple's SCSI CD-ROM drives (scsi_cdrom.c, where each is documented).
extern const scsi_cd_drive_t scsi_cd_drive_applecd_sc_plus;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_300i;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_300i_plus;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_600i;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_600i_sony;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_1200i;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_1600i;
extern const scsi_cd_drive_t scsi_cd_drive_applecd_24x;

// Every drive above, in catalogue order, NULL-terminated.
extern const scsi_cd_drive_t *const scsi_cd_drives[];

// The drive whose configuration name is `id`, or NULL.
const scsi_cd_drive_t *scsi_cd_drive_find(const char *id);

// The drive that answers INQUIRY with this vendor, product and revision, or
// NULL.  Trailing spaces are ignored, so the padded fields a device record
// holds match the bare strings of a descriptor.
const scsi_cd_drive_t *scsi_cd_drive_by_identity(const char *vendor, const char *product, const char *revision);

// The drive seated at target `which` of `bus`, or NULL when that target is not
// a CD-ROM drive or presents an identity no descriptor has.
const scsi_cd_drive_t *scsi_cd_drive_at(const scsi_t *bus, unsigned which);

// Put an empty CD-ROM drive `drive` at target `id` of a bus being built.
// SCSI is not hot-plug -- the guest's CD driver claims its targets at the
// boot-time bus scan -- so a configuration's CD-ROM drives exist from power-on,
// disc or no disc, and a later insert is a medium change on a drive that was
// always there.  A restore brings the drives back in the bus's own block.
struct scheduler;
void scsi_add_cd_drive(scsi_t *bus, int id, const scsi_cd_drive_t *drive);

// Declare a bay of the configuration at target `id` of a bus being built: a
// hard disk's (`cd` false) or a CD-ROM drive's, named `label` on the bus and
// `position` with the bus's name.  The bay is the device[id] object, with a
// medium in it or not; a hard disk with none answers no selection.
void scsi_declare_bay(scsi_t *bus, int id, bool cd, const char *label, const char *position);

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// A SCSI bus.  Built by the engine it takes the node being constructed
// (object_claim), wherever its family put it (machine.scsi, machine.scsi[1],
// ...gc.scsi[1]); otherwise it mounts at `machine.<name>` (a unit suite's
// bus).  The bus's bays are its
// `bus.device[n]` entries, named by that path.
scsi_t *scsi_init_named(struct object *node, struct scheduler *sched, const char *name);
// A bus that is its own node, `<controller>.bus` (class scsi_bus), for a
// controller whose node is not the bus's -- a 53C825A.  Built by the engine
// it takes the node being constructed.  The bus's node carries its block and
// takes /RESET.
scsi_t *scsi_init_bus(struct object *node, struct scheduler *sched);
extern const struct class_desc scsi_bus_class;

// A bus's bays, `device[n]` (the nodes scsi_init_bus makes).
extern const struct class_desc scsi_device_class;
// Load a saved bus over one as built: its block (signals, command block,
// device records, the transfer buffer) and its 5380's,
// if it has one.
void scsi_load(scsi_t *scsi, checkpoint_t *checkpoint);

void scsi_delete(scsi_t *scsi);

// Attach an NCR 5380 to this bus.  Only the machines that have one call this:
// the Plus, the 68030 glue machines (SE/30, IIcx, IIx), the MDU machines (IIci,
// IIsi) and the IIfx.  Everything else -- Quadras, AVs, PowerMacs, Network
// Servers -- drives the bus with a 53C96, a 53C825 or MESH and needs no 5380.
typedef struct scsi_5380 scsi_5380_t;
scsi_5380_t *scsi_5380_attach(scsi_t *bus); // its state loads with the bus (scsi_load)
// The chip that drives the bus (a 5380, a 53C96, MESH): the bus's parent,
// which the bus tells about wire events through its class operations (`ops`,
// static wiring set when the two are built together).  Every operation is
// optional: a chip that does not care about an event leaves it NULL.
typedef struct scsi_controller_ops {
    // The bus's selection time-out fired (scsi_bus_arm_select_timeout):
    // nobody answered the select the controller's own registers name.
    void (*select_timed_out)(void *chip);
    // The target entered COMMAND, DATA IN, MESSAGE OUT or MESSAGE IN, or
    // resumed a phase after MESSAGE OUT: REQ and the phase lines changed.
    void (*phase_changed)(void *chip);
    // The target entered DATA OUT (a fresh payload follows).
    void (*entered_data_out)(void *chip);
    // The target entered STATUS; `from_data_in` when straight out of DATA IN.
    void (*entered_status)(void *chip, bool from_data_in);
    // The bus went free: nothing is in flight for the controller any more.
    void (*bus_freed)(void *chip);
    // A DATA IN byte was taken by a bus-master pump (scsi_pop_data_in_byte):
    // true when the chip is in its DMA mode, where REQ then follows the data
    // that remains rather than dropping with the handshake.
    bool (*dma_mode)(void *chip);
    // A bus-master pump's DATA OUT byte (scsi_push_data_out_byte), through
    // the chip's own data path; NULL puts it straight onto the wire.
    void (*data_out_byte)(void *chip, uint8_t byte);
} scsi_controller_ops_t;
void scsi_set_controller(scsi_t *bus, void *chip, const scsi_controller_ops_t *ops);
void *scsi_controller(const scsi_t *bus);

// The bus's own node, <controller>.bus.
struct object *scsi_bus_object(scsi_t *bus);
// Device `unit`'s node (a bay: <bus>.device[unit]), or NULL.
struct object *scsi_device_object(scsi_t *bus, unsigned unit);

// Chip /RESET (68k RESET instruction → bus /RESET line): reset the controller
// to its power-on state, IRQ latch cleared.  See system_reset_devices.
void scsi_reset_pin(scsi_t *scsi);

// The device side of a SCSI bus reset: what every target on the wire sees when
// RST/ is pulsed, whichever controller pulsed it.
//
// RST/ is one signal, and nothing in the NCR 5380 design manual, the NCR
// 53C94/95/96 data manual, the LSI53C825A technical manual or ANSI X3.131-1986
// says a target behaves differently according to who asserted it.  So there is
// one implementation, in the bus, and each chip model calls it and then resets
// its OWN registers -- two different jobs that used to be tangled together in
// scsi_reset_pin() (which resets a 5380, and which the 53C825 engine was
// calling on machines that have no 5380).
//
// Per ANSI X3.131-1986 S5.2.2.1 and S6.1.3 this clears uncompleted commands,
// returns operating modes (MODE SELECT block size, PREVENT/ALLOW MEDIUM
// REMOVAL) to their defaults, and raises UNIT ATTENTION 0x29 on every
// populated target.
void scsi_bus_reset(scsi_t *bus, const char *cause);
// One target's share of a reset: what a BUS DEVICE RESET message does to the
// target it is sent to (X3.131-1986 S5.6.2, 6.1.3) and RST to every target --
// modes back to their defaults and a pending UNIT ATTENTION.  The bus phase is
// the caller's.
void scsi_bus_device_reset(scsi_t *bus, int target);
// The controller driving `bus` (the bus node's parent), the source of its log records
struct object *scsi_bus_controller_object(scsi_t *bus);
// The controller operation running on `bus`, the parent span of the commands it starts (0: none)
void scsi_bus_set_op_span(scsi_t *bus, uint32_t span);

// Arm a selection time-out: nobody answered, so tell me again in `ns`.
//
// "Wait, then report" is bus behaviour -- a target either asserts BSY within
// the period or it does not -- while the period itself and what gets reported
// are per-chip.  So the wait lives here and the chip supplies both ends.
//
// Why it must be a wait at all, from docs/internals/core/peripherals/scripts53c8xx.md:
// "Report it the moment nobody answers and the whole select-fail-report-retry
// cycle completes inside the driver's own doorbell write; the interrupt storm
// that follows never lets the clock tick, so the driver's own timers never
// expire and nothing ever gives up.  Configuring a bus means selecting every
// target on it, and most of them are not there: this is the common case, not
// the error case."
//
// With no scheduler underneath (the unit suites drive the models directly)
// there is no time to pass, so the controller is told at once.
//
// The wait is one event of the bus, keyed by the bus's path.  When it fires
// the bus calls its controller's select_timed_out (scsi_set_controller).
// Across a checkpoint the pending event in the scheduler's block IS the armed
// state: the bus saves nothing for it, and the controller's own registers say
// which select is waiting.
void scsi_bus_arm_select_timeout(scsi_t *bus, uint64_t ns);
void scsi_bus_cancel_select_timeout(scsi_t *bus);

void scsi_checkpoint(scsi_t *restrict scsi, checkpoint_t *checkpoint);

// === Device Types ===
// SCSI device type (HD vs CD-ROM); complete here, since scsi_add_device takes
// one by value
enum scsi_device_type {
    scsi_dev_none = 0,
    scsi_dev_hd,
    scsi_dev_cdrom,
};

// === Operations ===

void scsi_add_device(scsi_t *restrict scsi, int scsi_id, const char *vendor, const char *product, const char *revision,
                     image_t *image, enum scsi_device_type type, uint16_t block_size, bool read_only);

// The bus's NCR 5380 in its own terms: a register by its three select pins
// (0..7), and a /DACK cycle, which addresses no register.  The chip knows no
// address: its decoder wires the select pins and /DACK (the Plus's A9, a
// board's pseudo-DMA window).  A read with `peek` has none of its side
// effects.
uint8_t ncr5380_reg_read(scsi_t *scsi, unsigned reg, bool peek);
void ncr5380_reg_write(scsi_t *scsi, unsigned reg, uint8_t value);
uint8_t ncr5380_dack_read(scsi_t *scsi, bool peek);
void ncr5380_dack_write(scsi_t *scsi, uint8_t value);
extern const reg_port8_t ncr5380_reg_port; // the same four, as a register port

// The bus's 5380's IRQ and DRQ outputs, active high (line.h).  The board
// connects their receivers: a VIA's control inputs (the GLUE, inverted for
// the active-low pins), the RBV's flags, the IIfx's SCSI DMA wrapper, the
// BBU compacts' interrupt logic.
line_t *ncr5380_irq_line(scsi_t *scsi);
line_t *ncr5380_drq_line(scsi_t *scsi);

// Push a single byte into the SCSI buffer, bypassing the pseudo-DMA
// primer-slot gate. Used by the IIfx wrapper when the hardware-
// handshake mode (iHSKEN) is active — the wrapper hardware auto-
// handshakes every byte onto the SCSI bus during whatever phase is
// currently active, so the A/UX primer heuristic (which drops a
// leading $00 byte that differs in PC from the next byte) must not
// be applied. Handles both COMMAND-phase CDB bytes and DATA-OUT-phase
// data bytes — A/UX uses the same iHSKEN-armed write loop for both.
void scsi_hsken_data_out_byte(scsi_t *scsi, uint8_t byte);

// ============================================================================
// External bus-master pseudo-DMA helpers
// ============================================================================
//
// Used by machines whose SCSI architecture includes a custom DMA wrapper
// that acts as a bus master between the host's RAM and the NCR 5380's
// data register.  The IIfx SCSI DMA wrapper is one such device: with
// sDADDR, sDCNT, and sDCTRL.iHSKEN programmed plus the chip's MR_DMA
// set, the wrapper transfers bytes between RAM[sDADDR..sDADDR+sDCNT-1]
// and the chip's data register over REQ/ACK without CPU involvement,
// then asserts EOP (which the chip latches as end_of_dma → /IRQ).
//
// The wrapper code in src/machines/<machine>.c drives the transfer.
// These helpers expose just enough of the chip's internal state for an
// external pump function to do its job, modeled after how the real
// 5380's DACK line + bus-side state interact with an external DMA
// controller.

// Pop one byte from the chip's data-in buffer.  Returns true if a byte
// was available and writes it through `out`; false if the chip has no
// byte to deliver (wrong phase, or buffer empty).  Phase stays at
// data_in even when the buffer drains — the chip transitions to STATUS
// lazily, via the existing CSR-read deferred-phase mechanism, when the
// kernel handler reads CSR.  This models real hardware ordering: the
// target keeps the phase asserted until *after* the chip has latched
// EOP and the initiator has acked the IRQ.
bool scsi_pop_data_in_byte(scsi_t *scsi, uint8_t *out);
// The byte the (index+1)-th scsi_pop_data_in_byte from now would deliver,
// taking nothing (an inspection).  False where that pop would find none.
bool scsi_peek_data_in_byte(const scsi_t *scsi, size_t index, uint8_t *out);

// Push one byte into the chip's data-out / command buffer.  Mirrors the chip's
// auto-handshake ODR alias semantics: the byte is taken only if the target is
// asking for one, so a byte offered before the target has entered DATA OUT
// goes nowhere.  When the buffer fills, the chip dispatches: scsi_run_cmd() if
// currently in COMMAND phase, scsi_command_complete() if currently in DATA_OUT.
void scsi_push_data_out_byte(scsi_t *scsi, uint8_t byte);

// Signal "end of DMA" from an external bus master.  Equivalent to the
// EOP pin being asserted in real hardware: the chip latches end_of_dma
// and re-evaluates /IRQ.  Idempotent — calling when end_of_dma is
// already set just re-evaluates the IRQ.
void scsi_signal_eop(scsi_t *scsi);

// ============================================================================
// External-initiator API (53C96-class front-ends)
// ============================================================================
//
// The Quadra's NCR 53C96 (scsi_53c96.c) is a different protocol chip in
// front of the same bus/target/CD-ROM model.  It drives the bus through
// these calls instead of the 5380 register file: select puts the bus in
// COMMAND phase (CDB bytes then arrive via scsi_push_data_out_byte, and
// scsi_run_cmd dispatches on the full CDB exactly as for the 5380 paths); data
// phases use the pop/push helpers above; the status/message tail is
// stepped explicitly.

// Arbitrate + select `target`.  Returns false when no device answers
// (the front-end turns that into its selection time-out); on success the
// bus is in COMMAND phase.
bool scsi_external_select(scsi_t *scsi, int target);

// DATA-IN drained: the target transitions to STATUS (GOOD).  No-op unless
// the bus is in data_in with an empty buffer.
void scsi_external_data_in_complete(scsi_t *scsi);

// Pop the status byte (STATUS → MESSAGE-IN with COMMAND COMPLETE).
// Returns a negative errno if the bus is not in STATUS phase.
int scsi_external_status_byte(scsi_t *scsi);

// Read the message byte (stays in MESSAGE-IN).  A negative errno if not in MESSAGE-IN.
int scsi_external_message_byte(scsi_t *scsi);

// Message accepted / target disconnect: bus returns to FREE.
void scsi_external_release(scsi_t *scsi);
// A front-end that plays the target's own firmware (ATAPI) refuses the command
// in flight: the staged data is dropped, the bus goes FREE, and `target` holds
// the sense its next REQUEST SENSE reports.
void scsi_external_refuse(scsi_t *scsi, int target, uint8_t key, uint8_t asc, uint8_t ascq);
// The sense key `target` is holding (what REQUEST SENSE would report next).
// An ATAPI front-end copies it into the ATA error register after a CHECK
// CONDITION, where the host's driver reads it before asking for the rest.
uint8_t scsi_device_sense_key(const scsi_t *scsi, int target);

// Query whether MR_DMA is currently set in the chip's mode register.
// Used by bus-master pumps to gate transfers.
bool scsi_get_mr_dma(const scsi_t *scsi);

// Query whether the chip's /IRQ output is currently asserted.  Used by
// machine wrappers (IIfx) that re-evaluate their IRQ-enable gate on
// writes to their own control registers: if /IRQ is level-sensitive
// and the gate transitions from disable→enable, the wrapper should
// latch the still-asserted IRQ now rather than waiting for the next
// chip-side state change.
bool scsi_get_irq_active(const scsi_t *scsi);

// Enable/disable SCSI loopback test card (passive bus terminator).
// When enabled, initiator-driven signals are reflected back through
// status registers, emulating a connected SCSI diagnostic card.
void scsi_set_loopback(scsi_t *scsi, bool enable);

// Query whether SCSI loopback mode is active
bool scsi_get_loopback(scsi_t *scsi);

// Eject the medium at the given SCSI id (0..6).  The one place that decides
// whether a medium may leave a drive: both the guest's START/STOP UNIT and the
// host's device[N].eject() come through here, because PREVENT MEDIUM REMOVAL
// inhibits both routes (CDU-541 manual S5.2.14).
//
//   1       ejected
//   0       the slot was already empty
//  -EINVAL  bad arguments
//  -EBUSY   refused: PREVENT MEDIUM REMOVAL is set
//
// Callers report the refusal in their own terms -- a SCSI initiator gets
// CHECK CONDITION / ILLEGAL REQUEST / PREVENT BIT SET; the object model gets a
// message.
int scsi_eject_device(scsi_t *scsi, int id);

// === Object-model accessors ================================================
//
// Read-only views over the SCSI controller and its 8 device slots used
// by the `scsi` / `scsi.bus` / `scsi.devices` object classes. Phase is
// exposed as an integer with the canonical name table living in the
// object class so the VK_ENUM display works without leaking
// the internal phase enum across the public header.
//
// Slot index is 0..7 (the SCSI ID). Reads on an unpopulated slot
// return type=0 (none) / 0 / NULL — callers test `type` first.

// Bus phase as a small integer matching the order:
//   0=bus_free, 1=arbitration, 2=selection, 3=reselection, 4=command,
//   5=data_in, 6=data_out, 7=status, 8=message_in, 9=message_out
int scsi_get_bus_phase(const scsi_t *scsi);
// The same without running the lazy settle poll (an inspection).
int scsi_get_bus_phase_peek(const scsi_t *scsi);

// The three phase lines -- MSG (bit 2), C/D (bit 1), I/O (bit 0) -- as ANSI
// X3.131-1986 encodes them (Table 5-1: data out 000, data in 001, command 010,
// status 011, message out 110, message in 111).
//
// This is a property of the WIRE, so it lives here and every controller maps it
// into its own register layout: the 5380 shifts it into CSR bits 4:2, the 53C96
// reports it directly in STATREG bits 2:0, the 53C825 in SSTAT1/SBCL, MESH in
// bus_status0.  All four used to carry their own copy of this table.
//
// Non-transfer phases return 000, because that is what the deasserted lines
// read as -- see the definition for the two manuals that say so in as many
// words.  A chip that presents a phase the bus is NOT in (the 53C825 and MESH
// both fake MESSAGE OUT between select-with-ATN and the IDENTIFY) layers that
// on top itself: a virtual phase is chip state, not wire state.
//
// Inline, and deliberately: it is a pure six-entry constant of the wire with
// no state behind it, a 53C96 boot calls it forty million times, and living in
// the header means a suite that mocks the bus still gets the REAL table
// instead of a private copy that can drift from it.
static inline uint8_t scsi_phase_wire_bits(int phase) {
    switch (phase) {
    case scsi_data_out:
        return 0x0; // -  -  -
    case scsi_data_in:
        return 0x1; // -  -  I/O
    case scsi_command:
        return 0x2; // -  C/D -
    case scsi_status:
        return 0x3; // -  C/D I/O
    case scsi_message_out:
        return 0x6; // MSG C/D -
    case scsi_message_in:
        return 0x7; // MSG C/D I/O
    default:
        // NOT a fallback.  Outside an information transfer phase the three
        // lines are simply deasserted, and every chip that publishes them says
        // so in the same words: the NCR 53C94/95/96 data manual, Status
        // Register (read address 04), "the phase bits are not normally
        // latched"; the SYM53C825A data manual, SBCL (register 0B), "these bits
        // are not latched; they are a true representation of what is on the
        // SCSI bus at the time the register is read".
        //
        // So 000 during BUS FREE is what real hardware shows -- there is no
        // "invalid phase" encoding to report instead (X3.131 leaves 100 and 101
        // reserved, and they are not it).  Resist making this -1 and pushing
        // the choice back out to the chips: they have nothing to choose, and
        // three of them choosing separately is what this function replaced.
        return 0x0;
    }
}

// REQ and BSY as they currently stand on the bus.  Also wire state, also read
// by more than one chip.
bool scsi_bus_req(const scsi_t *scsi);
bool scsi_bus_bsy(const scsi_t *scsi);
// A FIFO initiator (the 53C96) about to hand the target a DATA OUT byte: ends
// the target's settle window and returns the cycles the CPU waits for REQ.
uint64_t scsi_bus_await_data_out_req(scsi_t *scsi);
int scsi_get_bus_target(const scsi_t *scsi);
int scsi_get_bus_initiator(const scsi_t *scsi);

// Per-device queries. `which` is the SCSI ID (0..7).
//   type:           0=none, 1=hd, 2=cdrom (matches `enum scsi_device_type`)
//   read_only:      block-write inhibit
//   medium_present: relevant for CD-ROM eject/insert state
//   block_size:     512 for HD, usually 2048 for CD-ROM
//   vendor/product: NULL when slot is empty
int scsi_device_type(const scsi_t *scsi, unsigned which);

// True when target `which` is a CD-ROM drive (with or without a disc).
bool scsi_device_is_cd_drive(const scsi_t *scsi, unsigned which);
bool scsi_device_present(const scsi_t *scsi, unsigned which);
bool scsi_device_read_only(const scsi_t *scsi, unsigned which);
bool scsi_device_medium_present(const scsi_t *scsi, unsigned which);
uint16_t scsi_device_block_size(const scsi_t *scsi, unsigned which);
const char *scsi_device_vendor(const scsi_t *scsi, unsigned which);
const char *scsi_device_product(const scsi_t *scsi, unsigned which);
const char *scsi_device_revision(const scsi_t *scsi, unsigned which);

// Get the image_t* mounted at the given SCSI id, or NULL if the slot
// is empty or the device has no medium loaded.
struct image *scsi_device_image(const scsi_t *scsi, unsigned which);

// The SCSI bus's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *scsi_object(scsi_t *self);

// A SCSI controller node's class (machine.scsi): what a family emits a bus as
// (machine_scsi_build_ops, machine_profile.h).
struct class_desc;
extern const struct class_desc scsi_class;

#endif // SCSI_H
