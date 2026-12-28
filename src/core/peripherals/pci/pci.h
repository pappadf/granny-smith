// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pci.h
// PCI subsystem — the bus controller, the slot tables, the card-kind
// registry, and the slots and cards the build engine makes.  See
// docs/internals/core/peripherals/pci.md.
//
// The shape is deliberately the proven NuBus one (nubus.h), upgraded
// where PCI is genuinely different:
//
//   * A machine has one pci_bus_t per HOST BRIDGE, which the bridge's
//     object owns.  Bridges are chipset, so the FAMILY creates the buses
//     (tnt/bandit.c) and registers its own builtin devices; the core never
//     includes a machine header.
//   * A slot is an object under the bridge that decodes it
//     (`<bridge>.slot[N]`), and the card in it is the slot's `card` child,
//     both declared by children() (pci_emit_slots).  The bridge's family
//     puts each card's device on the bridge's bus (pci_bus_seat_cards).
//   * A device answers config cycles.  Registered device → the generic
//     type-0 header (config_space.c) plus whatever quirks its ops claim;
//     unregistered IDSEL → all-ones, which is the whole "empty slot"
//     model.  A probe must never hang.
//   * Unlike NuBus, a device's REGIONS are not geographic: Open Firmware
//     sizes the BARs and assigns them at boot.  Each bridge hands its
//     PCI memory / I/O windows to the bus (pci_bus_add_window); the bus
//     claims them with a fault interface (empty space faults recoverably
//     — the BART contract) and dispatches an access inside a window to
//     whichever seated device currently decodes that address.
//   * Machines declare TOPOLOGY (pci_slot_decl_t), cards declare
//     ATTACHMENT (pci_attach_t), and compatibility is COMPUTED
//     (pci_card_fits_socket) — nobody enumerates (machine, card) pairs.

#ifndef PCI_H
#define PCI_H

#include "checkpoint.h"
#include "common.h"
#include "pci_card.h"
#include "value.h"

#include <stdbool.h>
#include <stdint.h>

struct config;
struct checkpoint;
struct display;
struct object;
typedef struct config config_t;
typedef struct checkpoint checkpoint_t;
typedef struct display display_t;

struct object_emit;
struct machine_slots;

// === Machine topology =======================================================

typedef enum pci_slot_kind {
    PCI_SLOT_ABSENT = 0, // not declared (an unpopulated IDSEL is
                         // electrically identical to absent — PCI has no
                         // NuBus-style EMPTY/ABSENT distinction)
    PCI_SLOT_BUILTIN, // soldered device the machine names (Control)
    PCI_SLOT_SOCKET, // physical connector — user-populatable
    // A builtin that stands in only while no SOCKET supplies a card of the
    // same class.  The Power Macintosh 9500 shipped with no onboard video
    // at all — it "requires a display card in a PCI slot" — so the emulated
    // machine fakes a Control/Chaos display purely so a cardless boot has
    // somewhere to draw.  Seating a real display card must retire the fake,
    // or the guest sees TWO monitors where the hardware has one.
    //
    // The test is by CLASS, not by name: the generic layer compares the
    // fallback's card_class against the classes the sockets resolved, so it
    // never learns any card's identity.
    PCI_SLOT_BUILTIN_FALLBACK,
} pci_slot_kind_t;

// One entry in a machine's PCI slot table.  Sentinel-terminated arrays end
// at the entry whose `slot` is 0.  TOPOLOGY ONLY: no window addresses
// (bridge truth, owned by the family), no card whitelists (computed), no
// interrupt-pin facts (INTA-D are strapped together per slot on these
// machines, so a slot has exactly one line).
typedef struct pci_slot_decl {
    int slot; // 1-based logical slot; 0 ends the array
    pci_slot_kind_t kind;
    const char *label; // "PCI slot A1" — Apple's name, what catalog.profile shows
    const char *detail; // "A1" — the firmware's slot name (AAPL,slot-name), secondary
    int bus; // family bus index (0 = Bandit 1, 1 = Bandit 2, 2 = VCI)
    int device; // PCI device number on that bus (the IDSEL AD line)
    int int_line; // the interrupt-controller line the strapped INTA-D reaches
    const char *builtin_card_id; // BUILTIN: resolved via pci_card_find()
    const char *default_card; // SOCKET: NULL = ships empty
    // SOCKET: Apple's recommended order for an added card (lowest first);
    // 0 = after every slot that has one, in table order.
    int fill_order;
    // BUILTIN or BUILTIN_FALLBACK: a soldered function, not a slot -- the
    // name the device has (none while a fallback stands down)
    // under the bridge that decodes it (the role's: `scsi`, `display`), as
    // entry `function_index` of that indexed name (`scsi[1]`), or as a plain
    // child with -1 (`display`); and no `slot[N]` object.  The declaration
    // still numbers it, for the description and catalog.profile.  NULL: a
    // slot.
    const char *function;
    int function_index;
} pci_slot_decl_t;

// True iff card kind `kind` may be seated in slot `s`.  COMPUTED, and the
// one predicate shared by the catalog.profile encoder and boot validation.
bool pci_card_fits_socket(const pci_slot_decl_t *s, const pci_card_kind_t *kind);

// The declaration of `slot` in `slots`, or NULL.
const pci_slot_decl_t *pci_slot_decl_find(const pci_slot_decl_t *slots, int slot);

// === Buses ==================================================================

// One bus per host bridge, owned by the bridge's object.  `index` is the
// family's own bus numbering and is what a slot declaration's `.bus` field
// names.  A device's owner takes it off the bus (pci_bus_remove_device)
// before freeing it: the owners -- a slot card's object, a family device's
// object -- are the bridge's children, destroyed before it, so the bus must
// not be left naming freed memory.  pci_bus_delete then clears only the
// devices still seated (the bridge's own header, in the bridge's block).
pci_bus_t *pci_bus_create(config_t *cfg, const char *name, int index);
void pci_bus_delete(pci_bus_t *bus);

// pci_space_t — which address space a window forwards / a region decodes —
// is declared in card.h, beside the region types that use it.

// Hand the bus one of the bridge's decode windows.  The bus claims
// `map_base .. map_base+size-1` on the physical map: an access there is
// dispatched to whichever seated device decodes the corresponding PCI
// address, and takes a recoverable transfer error when none does.  For a
// memory window the PCI address IS the physical address; for an I/O
// window only the low `pci_mask` bits are driven (Bandit drives 16).
void pci_bus_add_window(pci_bus_t *bus, pci_space_t space, uint32_t map_base, uint32_t size, uint32_t pci_base,
                        uint32_t pci_mask, const char *what);

// Introspection for a bridge window: the interface the bus claimed the
// window's physical range with, and its context.  The family gets these
// for free through memory_map_add; they are exported so a test (or a
// future debug surface) can drive a window's decode directly.
const memory_interface_t *pci_bus_window_iface(pci_bus_t *bus, int window);
void *pci_bus_window_ctx(pci_bus_t *bus, int window);

// Little-endian LANE REVERSAL on a bus.  A PowerPC in little-endian mode
// does not reorder bytes; it XORs the low three address bits of every
// access with 8-size (7/6/4 for a byte/halfword/word).  A host bridge that
// wants PCI to look byte-address-invariant to such a client undoes that by
// reversing its eight byte lanes: processor-bus byte n is PCI byte n^7.
// The bridge adapter flips it from the chipset register the firmware
// writes (Bandit mode-select, bandit.c), which the bridge names as the bus's
// lane source; the window dispatch applies it -- an N-byte access at window
// offset o reaches PCI offset o^(8-N) with its bytes reversed -- and a bus
// master consults it (pci_bus_lane_reverse) so the same reversal is applied
// on its way to host memory.  The bus keeps no copy of the register: the
// bridge says when it changed (pci_bus_lane_changed), and a restore needs
// nothing.
void pci_bus_set_lane_source(pci_bus_t *bus, bool (*reversed)(void *ctx), void *ctx);
void pci_bus_lane_changed(pci_bus_t *bus);
bool pci_bus_lane_reverse(const pci_bus_t *bus);

// A window access no seated device claims is a master abort.  By default
// it takes the recoverable transfer error (memory_signal_bus_error) — the
// Bandit/BART contract.  A bridge whose error reporting is programmable
// installs `faults`: it is asked on every abort and returns true to
// signal the error, false to terminate quietly (reads all-ones, writes
// dropped — Grackle with PICR1 TEA_EN/MCP_EN clear, MPC106UM §9.3.3.3).
void pci_bus_set_abort_policy(pci_bus_t *bus, bool (*faults)(void *ctx, bool write), void *ctx);

// Seat a device at `device_num` (its IDSEL AD line).  The bus never owns a
// device: a slot card belongs to its object, a family device to its family.
void pci_bus_add_device(pci_bus_t *bus, pci_device_t *dev, int device_num);
void pci_bus_remove_device(pci_bus_t *bus, pci_device_t *dev);
pci_device_t *pci_bus_device(pci_bus_t *bus, int device_num);

// Does this bus have anything seated on it at all?
bool pci_bus_is_populated(const pci_bus_t *bus);

// PCI RST# for the devices the family seated itself (the bridges' own
// headers, Grand Central's, Grackle's): each header returns to power-on and
// its ops->reset runs.  A slot card is reset by its own object.
void pci_bus_reset(pci_bus_t *bus);

// The whole config protocol, from a bridge adapter's point of view.
// Absent (device, function) reads all-ones; writes vanish.
uint32_t pci_bus_cfg_read(pci_bus_t *bus, int dev, uint32_t fn, uint32_t reg);
void pci_bus_cfg_write(pci_bus_t *bus, int dev, uint32_t fn, uint32_t reg, uint32_t byte, uint8_t value);

// === Region backing =========================================================
//
// A device declares WHAT backs each BAR; the bus decides WHERE and WHEN it
// appears, from the device's configuration header alone: whether a region
// decodes and where are functions of the header (the BAR latches and the
// command register's space gates), never a stored copy.  v1 offers the
// dispatcher backing: the region answers through the owning bridge window,
// whose cached per-page decode (window_resolve_page) finds the device, and
// buys correct fault semantics and support for non-linear apertures like
// Control's banked VRAM view.
void pci_bar_backing_iface(pci_device_t *dev, int bar, const memory_interface_t *iface, void *ctx);

// A frame-buffer aperture's plain pages as host memory.  The window's claim
// asks `host_page` (pci_card.h) for each page a single BAR decodes linearly
// and maps the bytes it returns as host memory, so the CPU's loads and
// stores run on the fast path; a page it declines stays on the handlers.
// A host page holds the bytes in the order the CPU addresses them only while
// the bridge's lanes are straight: with lanes reversed CPU byte a is PCI
// byte a^7, which no host page can show, so every page then stays on the
// handlers.  The device calls pci_bar_host_changed whenever an answer of
// `host_page` may change (an aperture's byte-swap mode, the memory size,
// a consumer that must see every access arriving or leaving).
void pci_bar_backing_host(pci_device_t *dev, int bar, uint8_t *(*host_page)(void *ctx, uint32_t off));
void pci_bar_host_changed(pci_device_t *dev);

// === The raster =============================================================
//
// A card's beam registers (the current line, the blank and sync bits) read
// the raster as of the VBL that runs its on_vbl (pci_tick_vbl): this is the
// cycles since that VBL, with the frame period the VBLs keep in *period (the
// machine's 60 Hz before a card has seen two).  A guest that takes the VBL
// interrupt and reads the beam finds it at the start of the blank.
uint64_t pci_card_frame_pos(const pci_device_t *dev, config_t *cfg, uint64_t *period);

// Declare a region this device decodes WITHOUT a BAR — a legacy or
// strapped decode, as on parts that predate BAR-based I/O.  See
// pci_fixed_region_t (card.h) for the match semantics; in short, the
// region answers `pci_addr` in [base, base+span) whose masked bits equal
// match_value, which expresses both an ordinary contiguous claim
// (match_mask 0) and ISA-style SPARSE decoding.  The handler is passed
// `pci_addr - base`, so a card does its own sub-decode and the bus needs
// no knowledge of the part's addressing.
//
// Faking an I/O BAR instead would be worse, not simpler: a BAR the card's
// own `reg` property does not mention is one Open Firmware sizes, finds
// and assigns — inventing an address the card does not decode and
// consuming I/O space its firmware expects to own outright.
void pci_device_add_fixed_region(pci_device_t *dev, pci_space_t space, uint32_t base, uint32_t span,
                                 uint32_t match_mask, uint32_t match_value, const memory_interface_t *iface, void *ctx);

// A device's header changed where its decode may have moved: what was
// resolved from the old header is dropped, and the next access decodes from
// the new one.  Called by config_space.c on every BAR / command write, and
// when a header is loaded or reset.
void pci_device_regions_changed(pci_device_t *dev);

// === Slots ==================================================================

// What one declared slot is built with, decided from the build options alone
// (pci_plan_slots): the card it seats and what the card is built from.
typedef struct pci_slot_plan {
    const pci_slot_decl_t *decl;
    // The card the slot seats; NULL leaves it empty.
    const pci_card_kind_t *kind;
    // What the checkpoint's description says about the slot (entry.slot 0:
    // nothing), and what the card is built from: the entry with a definite
    // monitor.
    slot_opts_t entry;
    slot_opts_t seat;
} pci_slot_plan_t;

// Plan every slot `slots` declares from the build options: a boot takes the
// document's entry for a slot (validated by machine_slots_resolve), else the
// declared default card; a built-in video's entry carries the build's
// monitor; a BUILTIN_FALLBACK stands down when a socket supplies a card of
// its class.  A restore (o->slots_definite) takes the description's seats as
// they stand.  At most `max`, the count returned.  Pure.
int pci_plan_slots(const pci_slot_decl_t *slots, const struct machine_slots *o, pci_slot_plan_t *out, int max);

// Declare, as children of the bridge at `place` (a path under the machine
// node), the slots of bus `bus_index`, each with the card its plan seats:
// `<place>.slot[N]` and `<place>.slot[N].card`; and its soldered functions
// (pci_slot_decl_t.function), each the device itself: `<place>.scsi[n]`.
// For a family's children().
void pci_emit_slots(struct object_emit *e, const char *place, int bus_index, const pci_slot_decl_t *slots,
                    const struct machine_slots *o);

// The device of the card in `slot`, or NULL for an empty or undeclared slot;
// a slot card's kind.
pci_device_t *pci_slot_device(config_t *cfg, int slot);

// Put every slot card of bus `bus_index` on `bus` at its slot's IDSEL, with
// its slot's interrupt line seeded into its header.  The bridge's family,
// once the bus exists (the bridge and its slots' cards are built).
void pci_bus_seat_cards(config_t *cfg, pci_bus_t *bus, int bus_index);

// Check one slot entry against the machine's slot table: the slot takes a
// card, the card exists and fits, it takes the options given and no video
// mode, its PROM is its own -- and with `roms_final`, that a card the entry
// names finds a PROM it requires.  machine.boot checks the document's entries
// with it, a restore the entries its checkpoint carries.  On false, `why`
// says what is wrong (`model` names the machine in it).
bool pci_slot_entry_check(const pci_slot_decl_t *slots, const char *model, const slot_opts_t *e, bool roms_final,
                          char *why, size_t why_len);

// VBL fan-out over the machine's slot cards, soldered functions included
// (the G3's Rage Pro): stamps each card's frame and runs its on_vbl.
void pci_tick_vbl(config_t *cfg);

// For the card and slot classes (pci_class.c): the expansion ROM a
// requires_prom kind runs, into *out (malloc'd, the caller's): a copy of the
// image the description names (the resolver read it), false when it names
// none;
// the default face of a ROM BAR a device
// backs with nothing of its own (dev->rom as big-endian bytes, $FF past it);
// and whether a restore's seat holds (logged when it does not).
bool pci_card_rom_copy(const rom_image_t *restored, rom_image_t *out);
extern const memory_interface_t pci_rom_bar_iface;
bool pci_slot_seat_valid(const pci_slot_decl_t *slots, const char *model, slot_opts_t *entry);

// === Interrupts =============================================================
//
// One line per slot: INTA-D are strapped together on these machines, so a
// multi-function card collapses onto one line.  The slot's line goes
// straight to the family's receiver (card_slots_connect_irq), which keeps
// whatever aggregate it needs; pci.c keeps none and never learns what a
// Grand Central is.  The line's level rides each card's checkpoint block
// (card_slot_save_irq), so no card restores it itself.
void pci_assert_irq(pci_device_t *dev);
void pci_deassert_irq(pci_device_t *dev);

// === Bus mastering ==========================================================
//
// A device moving data to or from HOST memory on its own: a command
// processor fetching its ring, writing a read pointer back, streaming a
// texture.  Three rules, all from the PCI architecture:
//   * gated on the device's command-register BUS_MASTER_EN (PCI_CMD_MASTER):
//     a device whose driver has not enabled mastering moves nothing — a
//     transfer that works with the bit clear is a fidelity bug;
//   * no IOMMU: a PCI address IS a guest-physical address on these machines,
//     and the CPU MMU is not in the path (the DBDMA rule);
//   * the bridge's lane reversal applies (pci_bus_lane_reverse): PCI byte n
//     of the transfer is host byte n^7 while the bridge is reversing.
// RAM moves through the backing store directly; anything else (a device
// register, unmapped space) takes the bus's slow path byte by byte.
//
// Both return the number of bytes moved: `len`, or 0 when the device may
// not master (not seated, or BUS_MASTER_EN clear) — a refused read leaves
// `buf` all-ones, what a master abort floats to.  Synchronous: PACING is
// the card's business (it schedules when it fetches), not the bus's.
uint32_t pci_dma_read(pci_device_t *dev, uint32_t phys, void *buf, uint32_t len);
uint32_t pci_dma_write(pci_device_t *dev, uint32_t phys, const void *buf, uint32_t len);

// === Object model ===========================================================

// The slot and card classes live in pci_class.c.

// Every registered card-driver id (catalog.pci_cards).
value_t pci_cards_list(void);

#endif // PCI_H
