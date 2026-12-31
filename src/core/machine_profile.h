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
#include "machine_config_decl.h"
#include "machine_params.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h> // strcmp (machine_profile_configure)

// Forward declarations
struct config;
struct nubus_slot_decl;
struct image;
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
    // token is not one of them.  RESOLVE ONLY -- the resolver puts the answer
    // in the description (builtin_sense) and the build carries it to the device.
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

// The catalogue id of the monitor that straps a port's sense lines to `sense`,
// for a port that enumerates its own monitors: the built-in CRT where there is
// nothing to choose, NULL where no listed monitor answers with that code.
static inline const char *builtin_video_monitor(const builtin_video_desc_t *bv, uint8_t sense) {
    const char *id, *monitor;
    uint8_t code;
    if (!bv || !bv->monitor_at)
        return NULL;
    if (!bv->monitor_sense)
        return bv->default_monitor;
    for (size_t i = 0; bv->monitor_at(i, &id, &monitor); i++)
        if (bv->monitor_sense(id, &code) && code == sense)
            return monitor;
    return NULL;
}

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

// The most PCI slots a card's SCSI bus can sit in.
#define CARD_SCSI_SLOTS 16

// One opened medium for a bay (system_media_open): the image handle plus,
// for a SCSI or ATAPI target, the identity the device presents.
typedef struct media_slot {
    int unit; // the SCSI id (or ATA unit) the bay is at
    struct image *img; // open handle; the machine owns it once attached
    // SCSI device identity: the drive presented to the guest.
    int scsi_type; // enum scsi_device_type value (1 = hd, 2 = cdrom)
    uint16_t block_size;
    bool read_only;
    char vendor[9];
    char product[17];
    char revision[5];
} media_slot_t;

// A place a medium goes: a bay, by its canonical path (a SCSI or ATA
// bus's "<bus>.device[<unit>]", the Lisa's "machine.disk"), with the label
// of the storage bus it is on.  Derived from the profile's storage
// declarations (machine_config.h) so that no caller -- the web frontend,
// headless, a script -- knows which bus a machine's disks hang off.
typedef struct media_bay {
    char path[MACHINE_STORAGE_BAY_MAX];
    const char *label;
} media_bay_t;

// Most default hard disks a caller asks for at once.
#define MEDIA_HD_BAYS_MAX 14

// The build engine's root step (machine_build.h), as the system drives it.
// A family's parameters: the machine node's entry in the description
// (machine_params.h), with the model's profile, and the typed reads of it
// every family makes -- its RAM, floppy drives, slot table -- and the ROM
// bytes the resolver found for the content id it names.
typedef struct machine_build_params {
    const struct hw_profile *profile;
    const machine_desc_t *desc;
    uint32_t ram_kb;
    int floppies;
    rom_image_t rom;
    const machine_slots_t *slots;
} machine_build_params_t;

// Run the family's build operations on the machine node, with `params` (its
// description) as the node's parameters.  0, or -1 when a construct failed
// (out of memory, a resource gone): the machine is then partly built, and
// machine_build_destroy takes down what exists.  A new machine is powered on
// once it is built; a restore's (`restore`, its checkpoint; NULL for a boot)
// is left as built, for machine_load_blocks.
int machine_build(struct config *cfg, checkpoint_t *restore, const struct object_build_ops *family, const void *params);

// The checkpoint the build in progress restores (NULL: a boot, or no build).
// One thing reads it during construction: a bay's medium, which a restore
// opens from what the checkpoint carries (media.h); every other object's
// state is its block, loaded after the build.
checkpoint_t *machine_build_restore(void);

// The lifecycle of the machine's object `o` and what it is called with
// (*self): its build operations' where they carry one (a shared class's
// object, called with what its construct made), else its class's, called
// with its data (object_life_resolve_fn; ctx is the machine).  What a block,
// a power-on and a reset walk over the tree all call.
const struct object_life *machine_object_life(void *ctx, struct object *o, void **self);

// Enter each object the build made in the machine's description (cfg->desc):
// its entry, by its canonical path, names its class.  False out of memory.
bool machine_build_describe(struct config *cfg);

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
// and the description `desc` reads: a block for every object the dry run
// (machine_describe) says saves one, each one its class's check accepts, and
// no block for an object it does not list; and every invariant across
// blocks holds over the facts the checks emitted.  Pure: it builds nothing,
// so a restore runs it before it takes the running machine down.
bool machine_validate(checkpoint_t *cp, const struct object_build_ops *family, const void *params,
                      const machine_desc_t *desc);

// A child built while the machine runs -- a bay's medium, at an insert --
// through the same engine that built the rest: `cls`'s construct and connect
// over `params`, under `parent` as `name`.  Its node, or NULL when it could
// not be built (nothing of it is left).  machine_destroy_child takes one
// down again (an eject): its destroy, and its node.
struct object *machine_build_child(struct config *cfg, struct object *parent, const char *name,
                                   const struct class_desc *cls, const void *params);
void machine_destroy_child(struct config *cfg, struct object *node);

// A medium went into the bay at path `bay` (a run-time insert, not a
// restore).  When that is the configuration's startup device and the machine
// has not run yet, the Start Manager is let wait for it (config_seed.c) and
// the profile's startup_medium hook sees it.
void machine_startup_medium_inserted(struct config *cfg, const char *bay, struct image *img);

// The `nth` object (0: the first) under the machine node whose class carries
// the role tag `role` (class_desc_t.role), in the tree's depth-first order:
// its node, or its instance data.  NULL when the machine has none.  How code
// that works on any model reaches a device -- the host's input to the
// machine's ADB bus or keyboard, the media path to a floppy controller --
// rather than through a pointer the machine publishes.
struct object *machine_find_role_node(const char *role, int nth);

// For a class in core built by the engine (machine_build.h has the rest):
// what the construct of its child `name` made, that child's node, and saying
// that its own construct failed.
void *machine_built_child(struct config *cfg, struct object *parent, const char *name);
struct object *machine_built_node(struct config *cfg, struct object *parent, const char *name);
void machine_build_fail(const char *why);
void *machine_find_role(const char *role, int nth);

// Destroy every object the engine built, in the reverse of the order they were
// constructed: each object's class's destroy, then the nodes.  (A family root
// keeps no state, so it has no destroy.)
void machine_build_destroy(struct config *cfg);

// Machine descriptor: static metadata for each emulated machine model, and
// the family that builds it.
struct pram_defaults; // rtc.h

// One ROM a model boots, named by the ROM's content id (rom.h; the row in
// rom_table.c), and the model's place among the models that ROM boots:
// rank 0 is the model a caller gets when it names none (the headless rom=
// alone), and rom.identify lists the ROM's models by rank.  The ranks of one
// ROM's models are 0, 1, 2, ... with no gaps (the rom unit suite checks it).
typedef struct profile_rom {
    const char *id; // NULL ends an array
    int rank;
} profile_rom_t;

// What one value of a scalar option (hw_profile_t.options) changes in the
// profile: while option `option` has the value `value`, the machine's NuBus
// slot table is `nubus_slots` and its board descriptor is `board`, in place
// of the profile's own (NULL: the profile's own).  The table is the whole
// slot table with that value -- the profile's slots and the ones the value
// adds -- so the hardware an option brings (the Centris 660AV's NuBus
// adapter card: a slot, and MUNI on the board) is data here, and every
// reader of the configured profile (machine_profile_configure) sees it.
typedef struct profile_option_tables {
    const char *option; // an option id; NULL ends an array
    const char *value; // one of its values
    const struct nubus_slot_decl *nubus_slots;
    const void *board;
} profile_option_tables_t;

typedef struct hw_profile {
    // Identity
    const char *name; // Human-readable, e.g. "Macintosh Plus"
    const char *id; // Short token, e.g. "plus"
    // The New Machine Model menu's group for this model (catalog.families):
    // one of machine.c's family labels, e.g. "Compact Macs"; and its place
    // in that group, oldest first.
    const char *menu_family;
    int menu_order;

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
    // The ROMs the model boots, by content id: what rom.identify reports as
    // the ROM's compatible models, and what machine.boot accepts.  Sentinel-
    // terminated (id == NULL).
    const profile_rom_t *roms;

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
    // agree.  The two feed different consumers -- the profile drives the
    // config dialog and the boot document's slot checks, the slots are built
    // from it -- so a divergence would offer a card for a socket that never
    // gets populated.  The same is so for pci_slots, which the TNT reads
    // from here.
    const struct nubus_slot_decl *nubus_slots;

    // PCI slot declarations — sentinel-terminated array of pci_slot_decl_t
    // (logical slot, kind, label, bus/device/interrupt line, builtin or
    // default card).  Topology only: which cards FIT a socket is computed
    // from the card registry (pci_card_fits_socket), not listed here.  The
    // machine's PCI slots are emitted from this same pointer
    // (pci_emit_slots), so the catalog.profile view and the runtime view
    // are identical by construction.  NULL for non-PCI machines.
    const struct pci_slot_decl *pci_slots;
    // The object that decodes each PCI bus, by the slot declarations' bus
    // index: a path under the machine node ("board.pci_bridge[0]"), where
    // the bus's slots and soldered functions are.  NULL for non-PCI machines.
    const char *const *pci_bus_places;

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
    // (on every machine that seeds it into parameter memory) are added by the registry.
    const config_option_decl_t *options;
    // The tables an option's value replaces (see profile_option_tables_t),
    // NULL-option terminated; NULL for none.
    const profile_option_tables_t *option_tables;
    // The storage buses (machine_config_decl.h), NULL-id terminated, and the
    // devices the default configuration puts on them.  The first hard disk
    // there is the default startup device.
    const storage_bus_decl_t *storage;
    const storage_device_decl_t *default_storage;
    // The machine seeds AppleTalk's on/off state into its parameter memory
    // (config_seed.h), so it has the "AppleTalk" option.
    bool appletalk;

    //
    // The PRAM the machine powers up with (rtc.h pram_defaults_t; the
    // tables are machines/runtime/pram_defaults.c).  NULL: all zero -- the
    // Open Firmware machines, whose NVRAM wants its partition format first,
    // and the Lisa, which has no such chip.
    const struct pram_defaults *pram;

    // Check a configuration's Open Firmware variables ("nvram": n pairs
    // packed as machine_desc_of_vars packs them) by setting them on the board's
    // factory store (of_nvram.h): NULL when it takes them all, else the
    // reason, with *bad naming the variable.  NULL hook: the model has no
    // NVRAM a configuration can set -- every 68k Mac, the PDM boards, and
    // the Network Servers, whose store starts blank.
    const char *(*of_nvram_check)(int n, const char *packed, const char **bad);

    // The startup device's medium went in before the first instruction
    // (machine_startup_medium_inserted): `partition` of `img` is the one to
    // start from (0: the disk).  The board corrects what its store was seeded
    // with before the disk could be read.  NULL: nothing to correct.
    void (*startup_medium)(struct config *cfg, struct image *img, int partition);

    // The programmer's interrupt switch (machine.interrupt_switch): held down
    // while `down`.  NULL: the model drives no interrupt switch.
    void (*interrupt_switch)(struct config *cfg, bool down);

    // How the machine is built (machine_build.h): the family's children and
    // connect, run on the machine node with the machine's description as
    // parameters (machine_build_params_t).  Machines of the same chipset
    // family share one (glue_family for the SE/30, IIcx and IIx, mdu_family
    // for the IIci and IIsi, and so on).  Everything a machine does after that --
    // its resets, its power-on, its frame tick, its display, its floppy
    // controller, its host input -- is an operation of one of the objects it
    // builds: the board's lifecycle, a chip's, a connection made in the
    // family's connect, or a role's operations (class_desc_t.role_ops).
    const struct object_build_ops *family;

    // Per-machine board descriptor — chipset-family data the shared family
    // interprets.  Typed by convention: the family casts it to its concrete
    // type.  NULL where a family serves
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

// The profile as a configuration has it: `p` with the tables of each option
// value the configuration chooses (option_tables) put in place of its own.
// `option(ctx, id)` is the configuration's value of option `id`, NULL for the
// option's default (a NULL `option`: every option at its default).  Returns
// `p` itself when no chosen value brings a table, else `buf`, filled.  The
// machine is built from the configured profile and keeps it as cfg->machine;
// catalog.profile describes the unconfigured one.
static inline const hw_profile_t *machine_profile_configure(const hw_profile_t *p,
                                                            const char *(*option)(const void *ctx, const char *id),
                                                            const void *ctx, hw_profile_t *buf) {
    const hw_profile_t *out = p;
    for (const profile_option_tables_t *t = p ? p->option_tables : NULL; t && t->option; t++) {
        const char *v = option ? option(ctx, t->option) : NULL;
        for (const config_option_decl_t *o = p->options; !v && o && o->id; o++)
            if (strcmp(o->id, t->option) == 0)
                v = o->default_value;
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
// machine_profile_configure with the options a machine description names.
const hw_profile_t *machine_profile_configured(const hw_profile_t *p, const machine_desc_t *desc, hw_profile_t *buf);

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
// The default CD-ROM drive, on a machine that has one; false otherwise.
bool profile_cdrom_bay(const hw_profile_t *p, media_bay_t *out);
// How many floppy positions the machine has (its floppy_slots).
int profile_floppy_count(const hw_profile_t *p);
// How many floppy drives THIS machine is built with: the configuration's
// count (positions left empty are not built), else the profile's.
int machine_floppy_count(const struct config *cfg);
// Build a SCSI bus on the node being constructed (`name` is that node's)
// with the configuration's bays on it: each device the configuration puts on
// it, by the bay's path, and its CD-ROM drives (empty; a load restores the
// device records over them, scsi_load).  `own_node`: the bus is its own node,
// `<controller>.bus` (scsi_init_bus), else a controller node with the bus
// under it.
struct scsi *machine_scsi_bus_init(struct object *node, struct config *cfg, const char *name, bool own_node);

// A SCSI bus as the build engine makes it (machine_build.h): emitted with
// these operations as a scsi_class node; `ncr5380` seats a 5380 on it.  With
// `own_node` it is emitted as the scsi_bus node `bus` of a controller whose
// node is not the bus's (a 53C825A), which drives it.
typedef struct machine_scsi_params {
    bool ncr5380; // a 5380 is the bus's register file
    uint32_t ncr53c96_hz; // else a 53C96 at this clock drives it (scsi_controller), 0: none
    bool bus_master; // the 53C96 is a bus master (its board's DMA pumps it)
    bool mesh; // else a MESH cell drives it (scsi_controller); its board wires its IRQ and DBDMA
    bool own_node; // the bus is its own node, `<controller>.bus` (scsi_bus_class): a 53C825A's
} machine_scsi_params_t;
extern const struct object_build_ops machine_scsi_build_ops;
// The CD-ROM drive model storage entry `d` is built as: the model it names,
// else the profile's (NULL when the machine takes no CD-ROM drive).
const struct scsi_cd_drive *machine_cd_drive_model(const hw_profile_t *p, const machine_storage_dev_t *d);

// === Machine-level insert (system.c) =======================================
// Put the image at `path` into the bay object at `bay->path`, through the
// bay's own `insert` (a hard disk, or with `cdrom` a CD: the bay must take
// that).  A SCSI bay the configuration has no device at yet is added by its
// bus's attach_hd / attach_cdrom.  Refuses an occupied bay.  Returns the bay
// object, or NULL with the reason in `err`.
struct object *system_bay_insert(struct config *cfg, const media_bay_t *bay, bool cdrom, const char *path, char *err,
                                 size_t errlen);
// One SCSI target's medium, for a bay class over a SCSI bus (the ATAPI back
// end): present, eject (0 ejected, -ENOENT nothing there, -EBUSY the guest has locked
// it) and its image.
bool system_media_present_scsi_bus(struct scsi *bus, int unit);
int system_media_eject_scsi_bus(struct scsi *bus, int unit);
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
// bay").  `bay` is the bay's canonical path (a floppy drive's included).
// Empty strings with no machine or no such bay.
void machine_bay_label(const char *bay, char *label, size_t label_len, char *position, size_t position_len);

// What the running machine's configuration puts in the bay at path `bay`:
// STORAGE_DEV_HD or STORAGE_DEV_CD, or 0 for no device there.
unsigned machine_bay_type(const char *bay);

// Set the machine node's display label to the active model name
// ("Macintosh IIcx"), or NULL to clear it back to the bare "machine" segment.
// Called from system_install / system_forget_machine.
void machine_set_active_label(const char *name);

#endif // GS_CORE_MACHINE_PROFILE_H
