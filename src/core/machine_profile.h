// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_profile.h
// PUBLIC machine descriptor + capability types.  This is the one machine-
// subsystem header the platform-agnostic core is allowed to include
// (system.c / system_internal.h store and read a `const hw_profile_t *`).  The
// machine *implementation* headers (glue/…, mdu/…, oss/…, lisa/…,
// runtime/…, the per-machine _internal.h) are off-limits to core — a CI
// layering check enforces that.
//
// machines/machine.h includes this and adds the implementation-side surface
// (the extern profile objects + the registry/object-model entry points).

#ifndef GS_CORE_MACHINE_PROFILE_H
#define GS_CORE_MACHINE_PROFILE_H

#include "checkpoint.h"
#include "common.h"
#include "cpu.h" // cpu_has_fpu (profile_has_fpu)
#include "machine_build_opts.h"
#include "machine_config_decl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declarations
struct config;
struct nubus_slot_decl;
struct image;
struct image_list;
struct object;
struct object_build_ops; // object.h
struct scsi;

// Floppy drive capabilities form a strict superset hierarchy:
//   FLOPPY_400K reads 400K only.
//   FLOPPY_800K reads 400K and 800K.
//   FLOPPY_HD   reads 400K, 800K, and 1.44 MB.
// `kind` names the *highest* format the drive supports; readers derive the
// rest from the table.  Wire form is the lowercase string returned by
// floppy_kind_to_string().
typedef enum floppy_kind {
    FLOPPY_400K = 0,
    FLOPPY_800K,
    FLOPPY_HD,
} floppy_kind_t;

// Convert a floppy_kind_t to its wire string ("400k" / "800k" / "hd").
const char *floppy_kind_to_string(floppy_kind_t kind);

// Kind of memory-management unit a machine carries.  Deliberately typed
// (not a bool): the debug UI must tell a 68030 PMMU (which has TC/CRP/SRP/
// TT0/TT1/MMUSR register views) apart from the Lisa's segment MMU (which
// does not) and from a machine with no MMU at all.  This is the single
// source of truth the capability probe exports as `mmu.kind`.
typedef enum mmu_kind {
    MMU_NONE = 0, // no MMU (compact 68000 Macs)
    MMU_68030_PMMU, // Motorola 68030 integrated PMMU
    MMU_LISA_SEGMENT, // Apple Lisa custom segment MMU
    MMU_68040, // Motorola 68040 integrated MMU (URP/SRP, fixed 3-level walk)
    MMU_PPC_601, // MPC601 integrated MMU (BAT + segment + hashed page table)
    MMU_PPC_604, // MPC604 integrated MMU (architected split I/D BATs + hashed page table)
    MMU_68851, // Motorola MC68851 PMMU on a 68020's coprocessor interface
} mmu_kind_t;

// Wire string for an mmu_kind_t ("none" / "68030_pmmu" / "lisa_segment" /
// "68040" / "ppc_601" / "ppc_604" / "68851").
const char *mmu_kind_to_string(mmu_kind_t kind);

// Main-CPU architecture of a machine.  The tagged
// discriminator for config_t's main-CPU handle: exactly one of the per-arch
// core pointers is non-NULL, selected by this tag.  Derived from
// hw_profile_t.cpu_model — never stored in the profile separately.
typedef enum cpu_arch {
    CPU_ARCH_M68K = 0, // Motorola 68000/68020/68030/68040 (src/core/cpu/)
    CPU_ARCH_PPC, // PowerPC — MPC601 / MPC604 / MPC750 (src/core/cpu/ppc/)
} cpu_arch_t;

// PowerPC model ids for hw_profile_t.cpu_model (the 68K ids live in cpu.h).
// All are models of the one `ppc` module (src/core/cpu/ppc/), discriminated
// by ppc_t.cpu_model the way cpu.c discriminates 68000/030/040.
#define CPU_MODEL_PPC601 601
#define CPU_MODEL_PPC604 604
#define CPU_MODEL_PPC750 750

// Main-CPU architecture implied by a profile's cpu_model.
static inline cpu_arch_t cpu_arch_for_model(int cpu_model) {
    return (cpu_model == CPU_MODEL_PPC601 || cpu_model == CPU_MODEL_PPC604 || cpu_model == CPU_MODEL_PPC750)
               ? CPU_ARCH_PPC
               : CPU_ARCH_M68K;
}

// A machine's built-in video as a display device: the port a monitor plugs
// into on the logic board (or the screen a compact Mac is built with).
//
// The registry (machines/machine.c) publishes it as catalog.profile's
// displays.builtin and validates a document's monitor through it.  The
// monitor list is a callback rather than an array so the family keeps
// whatever per-monitor data it needs private: the PDM's table carries a
// 3-bit sense strap the registry has no business seeing.
//
// On a machine whose built-in video is a BUILTIN slot's card kind -- a NuBus
// pseudo-slot (SE/30, IIci, IIsi) or a PCI device (Control, the Rage Pro, the
// Network Server's 54M30) -- that kind's monitor rows supply the monitors;
// such a profile sets only the label fields (and default_monitor) here and
// `slot_monitors` true.
// One saved mode a built-in video port starts in (the startup video mode):
// its depth, and the savedMode byte the port's slot PRAM record holds for it.
typedef struct builtin_startup_mode {
    uint8_t depth; // bits per pixel; 0 ends a list
    uint8_t saved_mode; // the record's byte 2
} builtin_startup_mode_t;

// The startup modes a built-in port offers on one monitor, as its ROM keeps
// them: the slot PRAM record (sPRAMRec) the ROM writes for that monitor,
// with byte 2 (the depth) the mode's, and the depths the ROM honours from a
// seeded record.  Measured per ROM: boot with the monitor, read the record,
// seed each depth code and see what the ROM brings the screen up at.
typedef struct builtin_startup {
    const char *monitor; // catalogue id; NULL ends a list
    uint16_t width, height;
    uint8_t record[8];
    builtin_startup_mode_t modes[7];
} builtin_startup_t;

typedef struct builtin_video_desc {
    const char *detail; // the chip, shown as secondary text: "Ariel II", "DAFB"
    // Enumerate the monitors the port takes: fill *id (the family's own
    // token, what the legacy monitor= argument names) and *monitor (its
    // shared catalogue id, monitor_catalog.h) for index i, or return false
    // once past the end.  "none" (an unplugged port) may be listed; it is
    // always available whether listed or not.
    bool (*monitor_at)(size_t i, const char **id, const char **monitor);
    // Resolve one of the tokens above to its monitor sense code; false if the
    // token is not one of them.  RESOLVE ONLY -- the caller puts the answer
    // into machine_build_opts_t and system_create carries it to the device.
    bool (*monitor_sense)(const char *id, uint8_t *out_sense);
    // The catalogue id of the monitor a stock machine has plugged in.
    const char *default_monitor;
    // The port also takes Apple's indexed sense codes 8..14 (the monitors that
    // answer the extended-sense probe), which the video_sense= debug override
    // may name: a Quadra's DAFB.
    bool indexed_sense;
    // The port's startup modes: the (pseudo-)slot whose PRAM record keeps the
    // saved mode, and the modes by monitor.  0 / NULL: it offers none.
    int startup_slot;
    const builtin_startup_t *startup;
    // The monitors come from the card kind in the machine's BUILTIN NuBus or
    // PCI slot (its nubus_monitor_t rows); monitor_at / monitor_sense are
    // NULL, and the legacy monitor= argument names a row's id.
    bool slot_monitors;
} builtin_video_desc_t;

// One floppy drive position.  Positions are fixed (at most two per machine);
// a position whose real counterpart can be empty (an external port, a second
// internal bay) is `optional` and offers "None".  The document names a
// position "fd<index>".
typedef struct floppy_slot {
    const char *label; // "Internal floppy drive"; NULL terminates the array
    floppy_kind_t kind; // the drive the position takes
    bool optional; // the position may hold no drive
    bool default_none; // ...and holds none in the default configuration
} floppy_slot_t;

// One auxiliary CPU core on a machine (heterogeneous multi-CPU): a
// peripheral processor executing real guest code on the main timeline
// (docs/internals/core/cpu/cores.md).  Exported as `capabilities.aux_cpus`.
struct aux_cpu_slot {
    const char *name; // instance name — the machine.<name> node; NULL terminates
    const char *arch; // ISA token, e.g. "dsp3210"
    uint32_t freq; // core clock in Hz
};

// Which bus a medium is attached through (media_slot_t below).
typedef enum media_bus {
    MEDIA_BUS_FLOPPY = 0, // unit = drive index
    MEDIA_BUS_SCSI, // unit = SCSI id; the device-identity fields apply
    // A machine's SECOND SCSI bus, where it has one.  The Apple Network
    // Servers carry two fast/wide channels and a SCSI id names a device on
    // neither without saying which channel it is on, so the bus has to
    // ride along with the medium.
    MEDIA_BUS_SCSI2,
    MEDIA_BUS_PROFILE, // Lisa/XL parallel-port ProFile (unit unused)
    // An ATA bus pair (the beige G3's two Heathrow cells): unit = cell * 2 +
    // device.  A hard disk is the ATA device itself; a CD-ROM is an ATAPI
    // drive, carried by the machine's ATAPI back end at SCSI id = unit.
    MEDIA_BUS_ATA,
    // The SCSI bus a PCI slot card brings with it (a 53C825A in a socket):
    // unit = slot * CARD_SCSI_IDS + SCSI id, so one media bus names every
    // card's bus.  The storage id is "pci_<slot>" (machine_storage_bus).
    MEDIA_BUS_CARD,
} media_bus_t;

// SCSI ids per card bus, and the most PCI slots a card bus can sit in.
#define CARD_SCSI_IDS   8
#define CARD_SCSI_SLOTS 16

// One medium to attach: the OPEN image handle plus the attachment
// coordinates (media_attach).
typedef struct media_slot {
    media_bus_t bus;
    int unit; // floppy drive index / SCSI id
    struct image *img; // open handle; the machine owns it once attached
    // SCSI device identity (MEDIA_BUS_SCSI only): the drive presented to the
    // guest.
    int scsi_type; // enum scsi_device_type value (1 = hd, 2 = cdrom)
    uint16_t block_size;
    bool read_only;
    char vendor[9];
    char product[17];
    char revision[5];
} media_slot_t;

// A ProFile block: 512 data bytes plus a 20-byte tag.  A property of the
// ProFile protocol (MEDIA_BUS_PROFILE), whatever machine the drive is on.
#define PROFILE_BLOCK_SIZE 532

// A place a medium goes: a bus and a unit on it (floppy drive index, SCSI id,
// or 0 for the one ProFile), with the label of the storage bus it is on.
// Derived from the profile's storage declarations (machine_config.h) so that
// no caller -- the web frontend, headless, a script -- knows which bus a
// machine's disks hang off.
typedef struct media_bay {
    media_bus_t bus;
    int unit;
    const char *label;
} media_bay_t;

// Most default hard disks a caller asks for at once.
#define MEDIA_HD_BAYS_MAX 14

// Machine lifecycle + host-input vtable.  The behavior half of a machine:
// hw_profile_t is pure descriptor DATA and points at one of
// these.  system.c / nubus.c / pci.c dispatch through it; every hook is
// NULL-safe.
// There is no checkpoint hook: the build makes the machine's objects, and
// each object whose class has a block saves and loads it under its path
// (checkpoint_blocks.h).
typedef struct machine_substrate {
    // How the machine is built (machine_build.h): the family's children,
    // construct and connect run on the machine node, with the machine's
    // description as parameters (machine_build_params_t).  A construct that
    // fails makes system_create tear down what was built and return NULL,
    // which machine_boot_apply already handles, so a machine that cannot be
    // constructed rejects the boot instead of leaving a half-built config.
    // The engine's objects are destroyed after `teardown`.
    const struct object_build_ops *build;
    // The board's /RESET net: every device THIS BOARD wires to it.
    //
    // /RESET is ONE bidirectional net with one destination list (MC68030 UM
    // 3rd ed. §5.10.1; Guide to the Macintosh Family Hardware 2e, the 68000
    // PDS signal table: "Master reset for entire board").  The emulator used
    // to hold two lists -- system_reset_devices() reset machine.scsi and
    // the NuBus cards and nothing else, while substrate->reset re-armed the ROM
    // overlay and disabled the MMU -- and they reset DISJOINT sets, which is
    // how two lists always end up.  They are one list now, and both entry
    // points call it.
    //
    // CPU-INTERNAL STATE IS NOT HERE.  On the 68030 the MMU is inside the
    // CPU, so an external chip reset must not touch it; that half lives in
    // cpu_hardware_reset / cpu_hardware_reset_040.  The dividing line is the
    // package boundary, which is the only line the hardware draws.
    //
    // The ROM overlay IS here, and that is not arbitrary: the overlay is a
    // VIA1 OUTPUT and VIA1 is on the net.  Guide p.256 -- "When VIA1 is
    // reset, it pulls the Overlay signal high, which causes the
    // memory-control IC (GLUE or MDU) to use the ROM overlay address map."
    //
    // NULL on the `lisa` substrate, and that is a GAP, not a statement about
    // the hardware: the Lisa physically resets -- from a guest executing the
    // 68000 RESET opcode among others -- and system_reset_devices falls back
    // to system_reset_common_devices for it.  (The Plus had the same gap; it
    // binds plus_bus_reset now.)
    //
    // Distinguish this from `nubus_slot_irq` and `pci_slot_irq` below, which
    // are NULL because the bus genuinely is not on the board.  A NULL that
    // means "no such hardware" and a NULL that means "not written yet" must
    // not read the same way here, or this header becomes the reason nobody
    // notices the second kind.
    void (*bus_reset)(struct config *cfg);
    // Power-on-only state: what switching the machine off and on clears that
    // the /RESET net does NOT reach -- latches and SRAM a chip initialises only
    // when power is applied.  Called by a power cycle (machine.restart) before
    // its level-2 reset, never by a reset.  NULL on a board whose every
    // volatile device is on the net.  The Lisa is the case that needs it: its
    // MMU's START latch is "satisfied automatically at power-on time" and
    // reset does not set it, while the descriptor RAM survives a reset and
    // does not survive a power loss (Lisa Hardware Reference Manual §2.3.3,
    // §4.7.2).
    void (*power_on)(struct config *cfg);
    void (*teardown)(struct config *cfg);

    // The seeding step of a new machine (level 4 only): after every device is
    // built with its factory content and before the first instruction, write
    // the parameter-memory records that follow from the configuration in
    // cfg->build_opts -- the startup device, AppleTalk on/off.  Not called on
    // a restore, a reset or a power cycle: the store is state from then on.
    // NULL on a machine with nothing to seed.
    void (*seed)(struct config *cfg);

    void (*trigger_vbl)(struct config *cfg);

    // Drive NuBus slot `slot` ($9..$E) /NMRQ active/inactive.  `umbrella_edge`
    // is true when this transition flips the "any slot asserted" aggregate.
    // Every NuBus machine implements it, and each converts the slot number to
    // its own controller's numbering ITSELF: GLUE → VIA2 port-A bit + CA1 on
    // the umbrella edge; MCU → VIA2 PA1-5 + /SLOTIRQ; MDU → the RBV's slot
    // register; OSS → OSS source bits; AV → PSC SInt bits 3-5; PDM → BART.
    // There is deliberately no shared "convert slot to an IRQ source mask"
    // helper: slot numbering matches a machine's interrupt-source numbering
    // only by coincidence, and the one that existed put a IIci's slot $C on
    // its NMI source (mdu.c).  Keeps nubus.c machine-agnostic — no cfg->via2
    // poke.  NULL on the three substrates with no NuBus --
    // `compact` (Plus), `lisa`, and `tnt`, which is PCI -- and they never
    // reach it.
    void (*nubus_slot_irq)(struct config *cfg, int slot, bool active);

    // Drive PCI slot `slot`'s strapped INTA-D line active/inactive.  The
    // PCI slot lines are level-sensitive and have no umbrella (each has
    // its own source bit in the machine's interrupt controller), so there
    // is no edge argument.  Implemented by every PCI machine (TNT → Grand
    // Central externals 23-25 / 27-29); keeps pci.c machine-agnostic.
    // NULL on machines without PCI slots.
    void (*pci_slot_irq)(struct config *cfg, int slot, bool active);

    // Floppy insertion + host-input injection + primary display.  The first
    // five ARE bound by all 9 substrates (Macs route to the shared mac_*
    // helpers, the Lisa to its FDC / COPS), so the NULL guards on them in
    // system.c are defence-in-depth rather than a fallback path -- do not
    // delete them, but do not read them as evidence that a substrate may skip
    // these either.
    //
    // `display` is the built-in video that is no slot device (the Plus, the
    // Lisa, the DAFB, CIVIC, Ariel); NULL where the built-in video, if any,
    // is a NuBus or PCI device.  system_display() shows the device the
    // configuration connected the monitor to, and this when no slot device
    // has it.
    int (*fd_insert)(struct config *cfg, int drive, struct image *disk);
    bool (*fd_present)(struct config *cfg, int drive);
    // Key identity across the whole model is the ADB RAW keycode (0x00-0x7F):
    // what an ADB keyboard transmits, not the Mac OS "virtual" code its
    // driver turns that into.  The two agree for every key but the arrows
    // (raw $3B-$3E, virtual $7B-$7E) and the right-hand modifiers (raw
    // $7B-$7D): a name that resolved to the virtual left arrow, $7B, pressed
    // Right Shift on every ADB Mac.  This holds whatever the machine's own
    // keyboard actually speaks.  That
    // was already true for every Mac -- system_keyboard_update hands the same
    // int to the ADB transceiver or to the Plus's M0110A, which converts on
    // the wire with Guide 2e p.282's `(adb << 1) | 1` plus its keypad
    // exceptions -- and the Lisa now joins, converting ADB to COPS from the
    // boot ROM's own key table.  Name resolution happens ONCE, above the
    // substrate, so a substrate never sees a key name.
    int (*input_key)(struct config *cfg, int adb_code, bool down);
    // Inject a byte in this machine's NATIVE keyboard encoding, direction bit
    // and all.  Not portable and deliberately so: it exists for tests that
    // drive a keyboard wire rather than press a key (the Lisa's COPS, whose
    // bit 7 is down/up).  NULL on every machine that has no such notion, and
    // the object surface reports that rather than guessing.
    int (*input_key_raw)(struct config *cfg, uint8_t byte);
    int (*input_mouse_move)(struct config *cfg, int x, int y, const char *mode);
    int (*input_mouse_button)(struct config *cfg, bool down, const char *mode);
    struct display *(*display)(struct config *cfg);

    // media_attach hands one opened image handle (plus its attachment
    // coordinates) to the running machine (0 = attached, the callee now owns
    // the handle; <0 = the caller must close it).  Macs bind the shared
    // floppy/SCSI implementation in system.c (by role)
    // (system_media_attach_std); the Lisa implements its own (parallel FDC +
    // ProFile).
    int (*media_attach)(struct config *cfg, const media_slot_t *slot);
    // The runtime half of the same dispatch, for the machine-level attach and
    // eject verbs (machine.attach_hd / attach_cdrom, the bays' insert and eject):
    // media_present says whether a medium is in (bus, unit) now; media_eject
    // takes it out (0 = ejected, -1 = no such bay or nothing there, -2 = the
    // guest has locked the door).  Macs bind system_media_present_std /
    // system_media_eject_std; a second SCSI bus or a ProFile adds its own.
    bool (*media_present)(struct config *cfg, media_bus_t bus, int unit);
    int (*media_eject)(struct config *cfg, media_bus_t bus, int unit);
    // The image in the hard-disk or CD bay (bus, unit) now, or NULL: what
    // machine.attach_hd / attach_cdrom find their bay by.  NULL hook = the standard
    // machine.scsi (system_media_image_std); a second SCSI bus, the ATA buses or
    // a ProFile add their own.
    struct image *(*media_image)(struct config *cfg, media_bus_t bus, int unit);

    // How many key-transition bytes this machine's keyboard queue holds
    // before it starts dropping, which is what keyboard.type costs itself
    // against: it refuses a line it could not deliver rather than typing half
    // of it.  0 means the ADB default.  The Lisa's COPS FIFO is 32 bytes
    // against the ADB ring's 128, so this cannot be one constant -- and it
    // was one constant, sized for ADB, until keyboard.type could reach a
    // Lisa at all.
    int key_queue_bytes;

    // What a device list calls this machine's keyboard-and-mouse node
    // (`machine.input`, a path that is the same on every machine) when the
    // machine has no ADB bus, and its one-line doc: the Lisa's COPS.  NULL
    // takes the neutral "Keyboard & Mouse".  Not read on a machine with an
    // ADB transceiver, whose node says ADB.
    const char *input_label;
    const char *input_doc;
} machine_substrate_t;

// The build engine's root step (machine_build.h), as the system drives it.
// A family's parameters: the machine's description -- the model's profile and
// the build options it was booted or restored with.
typedef struct machine_build_params {
    const struct hw_profile *profile;
    const machine_build_opts_t *opts;
} machine_build_params_t;

// Run the family's build operations on the machine node, with `params` (its
// description) as the node's parameters.  0, or -1 when a construct failed
// (out of memory, a resource gone): the machine is then partly built, and
// machine_build_destroy takes down what exists.  A new machine is powered on
// once it is built; a restore's (`restoring`) is left as built, for
// machine_load_blocks.  No checkpoint reaches construction.
int machine_build(struct config *cfg, bool restoring, const struct object_build_ops *family, const void *params);

// Write the block of every object of the machine that has one, under its
// path (checkpoint_blocks.h).
void machine_save_blocks(struct config *cfg, checkpoint_t *cp);

// A restore, once the machine is built: every object with a block reads it.
// Nothing runs after the loads.
void machine_load_blocks(struct config *cfg, checkpoint_t *cp);

// What a saved event names its source by (scheduler_set_source_key): the
// path of the first object, in the tree's order, whose data or built state
// is `source`.
bool machine_source_key(void *cfg, void *source, char *buf, size_t size);

// Whether the checkpoint `cp` holds what a build of `family` with `params`
// reads: a block for every object the dry run (machine_describe) says saves
// one, each one its class's check accepts.  Pure: it builds nothing, so a
// restore runs it before it takes the running machine down.  The objects a
// construct makes itself (a slot's card, an image in a bay) are checked by
// the restore that reads them.
bool machine_validate(checkpoint_t *cp, const struct object_build_ops *family, const void *params);

// The `nth` object (0: the first) under the machine node whose class carries
// the role tag `role` (class_desc_t.role), in the tree's depth-first order:
// its node, or its instance data.  NULL when the machine has none.  How code
// that works on any model reaches a device -- the host's input to the
// machine's ADB bus or keyboard, the media path to a floppy controller --
// rather than through a pointer the machine publishes.
struct object *machine_find_role_node(const char *role, int nth);

// For a class in core built by the engine (machine_build.h has the rest):
// what the construct of its child `name` made, and saying that its own
// construct failed.
void *machine_built_child(struct config *cfg, struct object *parent, const char *name);
void machine_build_fail(const char *why);
void *machine_find_role(const char *role, int nth);

// Destroy every object the engine built, in the reverse of the order they were
// constructed: the family's destroy on the machine node first, then each
// object's class's destroy, then the nodes.
void machine_build_destroy(struct config *cfg, const struct object_build_ops *family);

// Machine descriptor: static metadata for each emulated machine model.  The
// behavior (lifecycle + host input) lives on the bound machine_substrate_t.
struct pram_defaults; // rtc.h

typedef struct hw_profile {
    // Identity
    const char *name; // Human-readable, e.g. "Macintosh Plus"
    const char *id; // Short token, e.g. "plus"

    // Processor
    int cpu_model; // 68000, 68020, 68030, 68040, or a PowerPC id below
    uint32_t freq; // CPU clock in Hz
    // Typed MMU kind — the single source of truth behind the exported
    // `mmu.kind` capability.  FPU presence is derived from
    // cpu_model via cpu_has_fpu(), less `fpu_absent` below.
    mmu_kind_t mmu_kind;
    // The CPU is built without its FPU although its model has one: the
    // 68LC040 (Centris 610), or a 68030 board that fits no 68882 (the V8
    // family).  FPU presence is cpu_has_fpu(cpu_model) &&
    // !fpu_absent.
    bool fpu_absent;

    // Address space
    int address_bits; // 24 or 32
    uint32_t ram_default; // Bytes
    uint32_t ram_max; // Bytes
    uint32_t rom_size;

    // RAM size choices for the configuration dialog, in KB.
    // Zero-terminated array; the last valid entry is followed by 0.
    const uint32_t *ram_options;

    // Floppy positions, sentinel-terminated.
    //
    // ALWAYS point this at a table; say "this machine has none" with an EMPTY
    // one, `{ {0} }`, not with NULL.  An empty table has a declaration to hang
    // the explanation on -- q840av_floppy_slots carries "New Age reports 'no
    // drive' (ST3 = $FF) -- no floppy slots offered until a real New Age model
    // lands", which an absent field could not say.
    const floppy_slot_t *floppy_slots;
    // The canonical path of the floppy controller that drives them, whose
    // drive[n] is position n's bay: NULL is "machine.floppy" (every 68K
    // machine, the Lisa included); a PowerPC board's is a cell of its I/O
    // chip.
    const char *floppy_path;

    // The CD-ROM drive this machine takes -- every CD-ROM drive its
    // configuration has, and any CD attach: the identity it answers INQUIRY
    // with and its block size.  NULL on a machine that takes none (the Lisa).
    const struct scsi_cd_drive *cdrom_drive;

    // On-board video digitizer (the AV family's DMSD/VDC capture path).
    // Drives the exported `video_in` capability, which gates the frontend's
    // camera control the same way `fpu`/`mmu.kind` gate the debug panels.
    bool has_video_in;

    // On-board audio input (the AV family's Singer codec microphone path).
    // Drives the exported `audio_in` capability, which gates the frontend's
    // microphone control exactly as `video_in` gates the camera control.
    // Separate from `has_video_in` on purpose: the two seams are
    // independent, and a machine could plausibly have one without the other.
    bool has_audio_in;

    // The machine starts at real-time pacing in a front end whose user has
    // not picked one, instead of the accelerated default (the Lisa family).
    // Drives the exported `realtime_default` capability; a front-end
    // preference only, the core's own pacing default is paced either way.
    bool realtime_default;

    // Auxiliary CPU cores (heterogeneous multi-CPU, cores.md): peripheral
    // processors that execute real guest code but do not own time — the AV
    // family's DSP3210.  Sentinel-terminated (name == NULL); NULL when the
    // machine has none.  Drives the exported `capabilities.aux_cpus` list.
    const struct aux_cpu_slot *aux_cpus;

    // NuBus slot declarations — sentinel-terminated array of
    // nubus_slot_decl_t (slot id, kind, builtin card / default card).
    // Topology only: which cards FIT a configurable slot is computed from
    // the card registry (nubus_card_fits_socket), not listed here.
    // Used by catalog.profile to enumerate cards per slot and build
    // the per-card video-mode catalog the configuration dialog needs.
    // NULL for non-NuBus machines (Plus, …).  Every machine builds its slots
    // from THIS pointer (nubus_emit_slots), so the runtime view and the
    // profile view are the same object -- not two initialisers that have to
    // agree.
    //
    // They used to be two.  Eleven machines wrote the table into their board
    // descriptor as well, and this comment claimed the views were "guaranteed
    // identical" when the guarantee was really a hand-maintained invariant
    // nothing checked (they did all agree, as it happens).
    // The two feed different consumers -- the profile drives the config
    // dialog and the boot document's slot checks, the slots are built from it
    // -- so a divergence would have offered a card for a socket that
    // never gets populated.  Reading the profile directly is what makes the
    // sentence above true rather than aspirational; the same is already so
    // for pci_slots, which the TNT reads from here.
    const struct nubus_slot_decl *nubus_slots;

    // PCI slot declarations — sentinel-terminated array of pci_slot_decl_t
    // (logical slot, kind, label, bus/device/interrupt line, builtin or
    // default card).  Topology only: which cards FIT a socket is computed
    // from the card registry (pci_card_fits_socket), not listed here.  The
    // machine's `init` hands this same pointer to pci_init(), so the
    // catalog.profile view and the runtime view are identical by
    // construction.  NULL for non-PCI machines.
    const struct pci_slot_decl *pci_slots;

    // The machine's built-in video as a display device (see
    // builtin_video_desc_t): what catalog.profile publishes as
    // displays.builtin.  NULL on a machine that has none (the IIx, IIcx, IIfx
    // and the 9500 show their screen through a display card).
    const struct builtin_video_desc *builtin_video;

    // === Configuration space ================================================
    // What catalog.profile publishes as the machine-description tree beside
    // the slot tables above, and what a boot document is checked against.
    //
    // Family-specific scalar options (power supplies, keyswitch, …), NULL-id
    // terminated; NULL for none.  Memory (from ram_options) and AppleTalk
    // (on every machine whose substrate seeds it) are added by the registry.
    const config_option_decl_t *options;
    // The storage buses (machine_config_decl.h), NULL-id terminated, and the
    // devices the default configuration puts on them.  The first hard disk
    // there is the default startup device.
    const storage_bus_decl_t *storage;
    const storage_device_decl_t *default_storage;
    // The machine seeds AppleTalk's on/off state into its parameter memory
    // (machine_substrate_t.seed), so it has the "AppleTalk" option.
    bool appletalk;

    // Behavior: the lifecycle + host-input vtable for this machine.  Machines
    // of the same chipset family SHARE one substrate (glue_substrate for
    // SE/30-IIcx-IIx, mdu_substrate for IIci-IIsi, and so on).  A family with
    // one machine still gets its own -- the IIfx and both PowerPC families --
    // which is a statement about how many machines share the board, not about
    // how much code the family writes for itself.
    //
    // The PRAM the machine powers up with (rtc.h pram_defaults_t; the
    // tables are machines/runtime/pram_defaults.c).  NULL: all zero -- the
    // Open Firmware machines, whose NVRAM wants its partition format first,
    // and the Lisa, which has no such chip.
    const struct pram_defaults *pram;

    // Check a configuration's Open Firmware variables ("nvram": n pairs
    // packed as machine_build_opts_t.of_vars) by setting them on the board's
    // factory store (of_nvram.h): NULL when it takes them all, else the
    // reason, with *bad naming the variable.  NULL hook: the model has no
    // NVRAM a configuration can set -- every 68k Mac, the PDM boards, and
    // the Network Servers, whose store starts blank.
    const char *(*of_nvram_check)(int n, const char *packed, const char **bad);

    // "Bespoke substrate" is not "bespoke machine": every II-class 68k family,
    // the IIfx included, builds its core through m68k_board_core_children /
    // _construct / _connect (the Plus and the Lisa emit their own), and
    // every family's devices are the build engine's to destroy.  What a family keeps for itself is what
    // its hardware actually does differently -- for the IIfx, the OSS
    // interrupt controller, the FMC ROM-invert POST window, the SCSI DMA
    // engine, and a ROM overlay that doubles as a trip-wire.
    const machine_substrate_t *substrate;

    // Per-machine board descriptor — chipset-family data the shared substrate
    // interprets.  Typed by convention: the family
    // substrate casts it to its concrete type.  NULL where a substrate serves
    // exactly one machine and can therefore reach its data directly (Plus,
    // IIfx).  The IIfx does define a m68k_board_desc_t of its own -- it
    // simply has no second machine to vary against, so routing it through here
    // would add a cast without adding sharing.
    //
    // WHAT IT POINTS AT differs by family, because the families differ in
    // whether their machines vary in behaviour or only in data:
    //
    //   * Two-level (GLUE, MDU, MCU, AV) -- a board OBJECT carrying per-machine
    //     hooks plus a `.desc` pointer to the data.  These families need hooks
    //     because their members genuinely differ in behaviour: each GLUE board
    //     wires different signals to VIA2's pins, and the SE/30 has built-in
    //     video where the IIcx and IIx have NuBus.
    //   * One-level (PDM, TNT, Lisa) -- the DESCRIPTOR itself, pure data with
    //     no function pointers.  Their members are the same board with
    //     different clocks, banks and one or two option bits, so the variation
    //     fits in a field and is read as a branch (`pdm_board(cfg)->has_fast_scsi`,
    //     `tnt_board(cfg)->kind == TNT_BOARD_SHINER`) rather than a hook.
    //
    // NAMING follows from that, and holds tree-wide:
    //   <model>_board       -- whatever THIS field points at
    //   <model>_board_desc  -- a descriptor that is not itself that thing
    // So a two-level family has both; a one-level family has only <model>_board;
    // and iifx_board_desc is a descriptor no profile points at.
    const void *board;
} hw_profile_t;

// Registry: find a machine profile by id (NULL if unknown).
const hw_profile_t *machine_find(const char *id);

// True if `kb` is one of the RAM sizes the profile offers (ram_options).  The
// one check a boot document's ram= and a restored checkpoint's size both pass.
static inline bool hw_profile_ram_option_allowed(const hw_profile_t *p, uint32_t kb) {
    if (!p->ram_options)
        return false;
    for (const uint32_t *r = p->ram_options; *r; r++) {
        if (*r == kb)
            return true;
    }
    return false;
}

// True if the profile's CPU is built with its FPU: the model has one and the
// board does not leave it out (fpu_absent).
static inline bool profile_has_fpu(const hw_profile_t *p) {
    return cpu_has_fpu(p->cpu_model) && !p->fpu_absent;
}

// Registry: enumerate the built-in profiles.  *out_count receives the count.
const hw_profile_t *const *machine_list(size_t *out_count);

// The profile's default hard disks, in order, as attach bays: what
// machine.attach_hd's index and the headless hd= arguments name.  Writes up
// to `max` into `out` and returns the count.
int profile_hd_bays(const hw_profile_t *p, media_bay_t *out, int max);
// The first of those: where "the hard disk" goes.  False with no bay at all.
bool profile_default_hd_bay(const hw_profile_t *p, media_bay_t *out);
// The default CD-ROM drive, on a machine that has one; false otherwise.
bool profile_cdrom_bay(const hw_profile_t *p, media_bay_t *out);
// How many floppy positions the machine has (its floppy_slots).
int profile_floppy_count(const hw_profile_t *p);
// How many floppy drives THIS machine is built with: the configuration's
// count (positions left empty are not built), else the profile's.
int machine_floppy_count(const struct config *cfg);
// Build SCSI bus `bus_id` (the object name, "scsi" / "scsi2") with the
// configuration's CD-ROM drives on it; a load restores its device records
// over them (scsi_load).
struct scsi *machine_scsi_bus_init(struct config *cfg, const char *bus_id);

// A SCSI bus as the build engine makes it (machine_build.h): emitted with
// these operations as a scsi_class node, named by its storage id (scsi,
// scsi2) -- or an entry of the indexed `scsi`, named by `bus_id`;
// `ncr5380` seats a 5380 on it.
typedef struct machine_scsi_params {
    const char *bus_id; // the storage id when it is not the node's name (an entry: scsi[1] is "scsi2")
    bool ncr5380; // a 5380 is the bus's register file
    uint32_t ncr53c96_hz; // else a 53C96 at this clock drives it (scsi_controller), 0: none
    bool bus_master; // the 53C96 is a bus master (its board's DMA pumps it)
    bool mesh; // else a MESH cell drives it (scsi_controller); its board wires its IRQ and DBDMA
} machine_scsi_params_t;
extern const struct object_build_ops machine_scsi_build_ops;
// The CD-ROM drive model storage entry `d` is built as: the model it names,
// else the profile's (NULL when the machine takes no CD-ROM drive).
const struct scsi_cd_drive *machine_cd_drive_model(const hw_profile_t *p, const machine_storage_dev_t *d);
// The SCSI bus every card in a PCI socket that brings one (a 53C825A) comes
// with: machine.pci_<slot>, declared by a PCI family's children() beside the
// card, and given to the card by the family's connect.
struct object_emit;
void machine_card_scsi_bus_children(struct object_emit *e, const machine_build_params_t *p);
void machine_card_scsi_buses_connect(struct config *cfg, struct object *machine);

// === Machine-level attach and eject (system.c) =============================
// Open `path` as the medium `bay` takes (a hard disk, or with `cdrom` a CD)
// and attach it through the substrate's media_attach.  Refuses an occupied
// bay.  0 on success; -1 with the reason in `err`.
int system_media_attach_path(struct config *cfg, const media_bay_t *bay, bool cdrom, const char *path, char *err,
                             size_t errlen);
// Take the medium out of (bus, unit) through the substrate's media_eject:
// 0 ejected, -1 no such bay or nothing there, -2 the guest has locked it.
int system_media_eject(struct config *cfg, media_bus_t bus, int unit);
// The standard media_present / media_eject over the floppy and the SCSI buses (by role),
// and the per-bus halves a substrate with a second SCSI bus reuses.
bool system_media_present_std(struct config *cfg, media_bus_t bus, int unit);
int system_media_eject_std(struct config *cfg, media_bus_t bus, int unit);
bool system_media_present_scsi_bus(struct scsi *bus, int unit);
int system_media_eject_scsi_bus(struct scsi *bus, int unit);
// The image in the hard-disk or CD bay (bus, unit), through the substrate's
// media_image (the standard machine.scsi when it has none); NULL when empty.
struct image *system_media_image(struct config *cfg, media_bus_t bus, int unit);
struct image *system_media_image_std(struct config *cfg, media_bus_t bus, int unit);
struct image *system_media_image_scsi_bus(struct scsi *bus, int unit);

// === Object-model topology =================================================
// The single `machine` container node — all emulated hardware nests under it
// (machine.cpu, machine.scsi.device[0].image, …).  Defined in
// machines/machine.c but declared here (the one machine header core may
// include) so subsystem *_init code can attach hardware to it instead of the
// root.  Lazily created; a process-singleton that outlives every cfg.
struct object *machine_object(void);

// What the running machine's configuration calls one of its bays, for the
// bay objects' `label` and `position`: `label` is the bay's own name on its
// bus ("ID 0 · Internal hard disk bay", "Master", "Internal floppy drive"),
// `position` that with the bus's ("Internal SCSI · ID 0 · Internal hard disk
// bay").  `bus_id` is the storage bus the bay is on ("scsi", "ata0",
// "profile", "pci_1"), or "floppy" for floppy drive `unit`.  Empty strings
// with no machine or no such bay.
void machine_bay_label(const char *bus_id, int unit, char *label, size_t label_len, char *position,
                       size_t position_len);

// What the running machine's configuration puts at `unit` of storage bus
// `bus_id`: STORAGE_DEV_HD or STORAGE_DEV_CD, or 0 for no bay there.
unsigned machine_bay_type(const char *bus_id, int unit);

// Set the machine node's display label to the active model name
// ("Macintosh IIcx"), or NULL to clear it back to the bare "machine" segment.
// Called from system_create / system_destroy.
void machine_set_active_label(const char *name);

#endif // GS_CORE_MACHINE_PROFILE_H
