// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// memory.h
// Public interface for memory map management.

#ifndef MEMORY_H
#define MEMORY_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "gs_assert.h"
#include "machine_params.h" // rom_image_t

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// === Macros ===
// Big-endian access through a host pointer.  The guest may address any of
// these at an odd byte, and the 68020+ and PowerPC cores both permit
// misaligned data operands, so the access is expressed as a memcpy rather
// than a pointer cast: casting is undefined for both alignment and strict
// aliasing, and it is the C abstract machine imposing that requirement, not
// the emulated hardware.  The compiler folds the memcpy away -- the emitted
// code is byte-identical on aarch64 (gcc), x86-64 (clang) and wasm32 (emcc),
// for every width, loads and stores; on wasm the only delta is that the
// alignment hint becomes honest (p2align=0) instead of a false claim of
// natural alignment.  These are common.h's RD_BE*/WR_BE* under the name that
// marks a guest-memory access: one family, one expansion.  (They used to
// route through static inline memory_load_host* helpers; gcc and emcc both
// inline those at -Og, but the macros need no such reliance.)
#define LOAD_BE8(p)  (*(const uint8_t *)(p))
#define LOAD_BE16(p) RD_BE16(p)
#define LOAD_BE32(p) RD_BE32(p)

#define STORE_BE8(p, v)  (*(uint8_t *)(p) = (uint8_t)(v))
#define STORE_BE16(p, v) WR_BE16((p), (v))
#define STORE_BE32(p, v) WR_BE32((p), (v))

// === Type Definitions ===
struct mmu_state;

// A device's bus interface.  `read_*` is the guest's access and may have the
// hardware's read side effects (a status toggle, a RAMDAC phase step, a FIFO
// pop, a flag cleared on read).  `peek_*` is an inspection: it returns what
// the matching read would return now and changes nothing in the device.  The
// debugger's reads (memory.peek/.dump, find.*, the Mac-globals and
// disassembly views) use peek_* and fall back to read_* where it is NULL, so
// a device whose reads have any side effect MUST implement peek_* (#159).
// A missing width composes from the narrower peek, as reads do.
//
// `write_line` (optional) takes a whole data-cache line, MEM_LINE_SIZE bytes
// at a line-aligned `addr`, in the interface's address order: what a CPU's
// castout puts on the bus as one burst.  Without it a line arrives as
// write_uint32 calls in address order.
struct mem_dev_desc;
// A device's handlers.  The contract every dispatcher follows (the memory
// map, the Lisa I/O space, a PCI window) through the memory_iface_* helpers
// below:
//   - a NULL wide slot (16/32) is composed from the narrower ones,
//     big-endian: a 32-bit access from two 16-bit ones where there is a
//     16-bit slot, else from four bytes;
//   - a wide access at an address that is not a multiple of its width is
//     split into byte accesses (the bus cycles the CPU makes);
//   - a NULL byte slot reads 0xFF and drops writes;
//   - a NULL peek slot falls back to the narrower peek, then to the read.
// So a device implements only the widths it decodes differently; a wide
// handler that only composes bytes is redundant.
typedef struct memory_interface {
    uint8_t (*read_uint8)(void *device, uint32_t addr);
    uint16_t (*read_uint16)(void *device, uint32_t addr);
    uint32_t (*read_uint32)(void *device, uint32_t addr);
    void (*write_uint8)(void *device, uint32_t addr, uint8_t data);
    void (*write_uint16)(void *device, uint32_t addr, uint16_t data);
    void (*write_uint32)(void *device, uint32_t addr, uint32_t data);
    uint8_t (*peek_uint8)(void *device, uint32_t addr);
    uint16_t (*peek_uint16)(void *device, uint32_t addr);
    uint32_t (*peek_uint32)(void *device, uint32_t addr);
    void (*write_line)(void *device, uint32_t addr, const uint8_t *bytes);
    // Optional, for a bus window (pci.c): the window's own decode, asked for
    // the device-page descriptor (mem_dev_desc_t) of the page at window
    // offset `addr`.  Fills `out` and returns true when one handler decodes
    // the whole page; false leaves the page on the window's per-access path.
    // Set, the interface itself is never dispatched from the fast tables.
    bool (*resolve_page)(void *device, uint32_t addr, struct mem_dev_desc *out);
} memory_interface_t;

// A byte read through `m` on behalf of an I/O island that fronts the device:
// the guest's read, or, for an inspection (`peek`), the device's peek_uint8
// where it has one.  An island's own peek routes through this so the device
// behind it is inspected, not read.
static inline uint8_t memory_iface_read8(const memory_interface_t *m, void *dev, uint32_t addr, bool peek) {
    if (peek && m->peek_uint8)
        return m->peek_uint8(dev, addr);
    return m->read_uint8 ? m->read_uint8(dev, addr) : 0xFF;
}

// The wide accesses by the interface contract above (the one composition).
// A wide access at an address that is not a multiple of its width is several
// bus cycles on the real machine -- the 68030/68040 split it by byte lane,
// the byte at the lowest address landing in the most significant byte -- and
// a device sees each of them at its own address (MacTest Pro reads the 24AC's
// sense register with a longword move at $D8000D).
static inline uint32_t memory_iface_read_bytes(const memory_interface_t *m, void *dev, uint32_t addr, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v = (v << 8) | memory_iface_read8(m, dev, addr + i, false);
    return v;
}
static inline void memory_iface_write_bytes(const memory_interface_t *m, void *dev, uint32_t addr, uint32_t value,
                                            unsigned n) {
    if (!m->write_uint8)
        return;
    for (unsigned i = 0; i < n; i++) // most significant byte first
        m->write_uint8(dev, addr + i, (uint8_t)(value >> ((n - 1 - i) * 8)));
}
static inline uint16_t memory_iface_read16(const memory_interface_t *m, void *dev, uint32_t addr) {
    if ((addr & 1u) == 0 && m->read_uint16)
        return m->read_uint16(dev, addr);
    return (uint16_t)memory_iface_read_bytes(m, dev, addr, 2);
}
static inline uint32_t memory_iface_read32(const memory_interface_t *m, void *dev, uint32_t addr) {
    if (__builtin_expect((addr & 3u) != 0, 0))
        return memory_iface_read_bytes(m, dev, addr, 4);
    if (m->read_uint32)
        return m->read_uint32(dev, addr);
    if (m->read_uint16)
        return ((uint32_t)m->read_uint16(dev, addr) << 16) | m->read_uint16(dev, addr + 2);
    return memory_iface_read_bytes(m, dev, addr, 4);
}
static inline void memory_iface_write8(const memory_interface_t *m, void *dev, uint32_t addr, uint8_t value) {
    if (m->write_uint8)
        m->write_uint8(dev, addr, value);
}
static inline void memory_iface_write16(const memory_interface_t *m, void *dev, uint32_t addr, uint16_t value) {
    if ((addr & 1u) == 0 && m->write_uint16) {
        m->write_uint16(dev, addr, value);
        return;
    }
    memory_iface_write_bytes(m, dev, addr, value, 2);
}
static inline void memory_iface_write32(const memory_interface_t *m, void *dev, uint32_t addr, uint32_t value) {
    if (__builtin_expect((addr & 3u) != 0, 0)) {
        memory_iface_write_bytes(m, dev, addr, value, 4);
        return;
    }
    if (m->write_uint32) {
        m->write_uint32(dev, addr, value);
        return;
    }
    if (m->write_uint16) {
        m->write_uint16(dev, addr, (uint16_t)(value >> 16));
        m->write_uint16(dev, addr + 2, (uint16_t)value);
        return;
    }
    memory_iface_write_bytes(m, dev, addr, value, 4);
}
// An inspection: the device's peek where it has one, composed from the
// narrower peek, else the read (a device without peek_* has no read side
// effects to avoid).
static inline uint8_t memory_iface_peek8(const memory_interface_t *m, void *dev, uint32_t addr) {
    return memory_iface_read8(m, dev, addr, true);
}
static inline uint16_t memory_iface_peek16(const memory_interface_t *m, void *dev, uint32_t addr) {
    if (m->peek_uint16)
        return m->peek_uint16(dev, addr);
    if (m->peek_uint8)
        return (uint16_t)((memory_iface_peek8(m, dev, addr) << 8) | memory_iface_peek8(m, dev, addr + 1));
    return memory_iface_read16(m, dev, addr);
}
static inline uint32_t memory_iface_peek32(const memory_interface_t *m, void *dev, uint32_t addr) {
    if (m->peek_uint32)
        return m->peek_uint32(dev, addr);
    if (m->peek_uint16 || m->peek_uint8)
        return ((uint32_t)memory_iface_peek16(m, dev, addr) << 16) | memory_iface_peek16(m, dev, addr + 2);
    return memory_iface_read32(m, dev, addr);
}

// A register face that reads through one `<face>_rd8/16/32(ctx, addr, peek)`:
// stamps out the guest's `<face>_read8/16/32` (peek false) and the
// inspection's `<face>_peek8/16/32` (peek true) around them.
#define MEMORY_READ_FACE(face)                                                                                         \
    static uint8_t face##_read8(void *ctx, uint32_t a) {                                                               \
        return face##_rd8(ctx, a, false);                                                                              \
    }                                                                                                                  \
    static uint16_t face##_read16(void *ctx, uint32_t a) {                                                             \
        return face##_rd16(ctx, a, false);                                                                             \
    }                                                                                                                  \
    static uint32_t face##_read32(void *ctx, uint32_t a) {                                                             \
        return face##_rd32(ctx, a, false);                                                                             \
    }                                                                                                                  \
    static uint8_t face##_peek8(void *ctx, uint32_t a) {                                                               \
        return face##_rd8(ctx, a, true);                                                                               \
    }                                                                                                                  \
    static uint16_t face##_peek16(void *ctx, uint32_t a) {                                                             \
        return face##_rd16(ctx, a, true);                                                                              \
    }                                                                                                                  \
    static uint32_t face##_peek32(void *ctx, uint32_t a) {                                                             \
        return face##_rd32(ctx, a, true);                                                                              \
    }

// The designated initialisers of a face's nine width handlers
// (`<face>_read8/16/32`, `<face>_write8/16/32`, `<face>_peek8/16/32`), for a
// `static const memory_interface_t` that adds members of its own (write_line).
#define MEMORY_IFACE_FIELDS(face)                                                                                      \
    .read_uint8 = face##_read8, .read_uint16 = face##_read16, .read_uint32 = face##_read32,                            \
    .write_uint8 = face##_write8, .write_uint16 = face##_write16, .write_uint32 = face##_write32,                      \
    .peek_uint8 = face##_peek8, .peek_uint16 = face##_peek16, .peek_uint32 = face##_peek32

// Defines `static const memory_interface_t <face>_iface` over the face's nine
// width handlers.  The context is passed beside the table at every mapping
// (memory_map_add, pci_bar_backing_iface), so one table serves every instance.
#define MEMORY_IFACE(face) static const memory_interface_t face##_iface = {MEMORY_IFACE_FIELDS(face)}

struct memory;
typedef struct memory memory_map_t;

// The board's bus-error window: the inclusive address range where "no chip
// answered" ends in a bus error (the board's watchdog) instead of the bus
// floating to $FF.  A property of the board's bus, fixed at construction.
// lo > hi is an empty window.
typedef struct memory_bus_err_window {
    uint32_t lo;
    uint32_t hi;
} memory_bus_err_window_t;

// A board with no bus-error watchdog: every unanswered access floats to $FF.
#define MEMORY_BUS_ERR_NONE ((memory_bus_err_window_t){.lo = 1u, .hi = 0u})

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// Initialise a memory map with parameterised address space and RAM/ROM sizes.
// address_bits: 24 for Plus (16 MB), 32 for SE/30 (4 GB)
// ram_size: RAM size in bytes (e.g. 0x400000 for Plus)
// rom_size: ROM size in bytes (e.g. 0x020000 for Plus)
// bus_err: the board's bus-error window (MEMORY_BUS_ERR_NONE for none)
// rom: the ROM to build the region with (copied in; NULL or empty leaves it
//      zero); a restore passes the ROM its description resolved
// RAM is left uncleared: exactly one of memory_map_power_on (a new machine, a
// power cycle) and memory_map_load (a restore) fills it.
memory_map_t *memory_map_init(struct object *node, int address_bits, uint32_t ram_size, uint32_t rom_size,
                              memory_bus_err_window_t bus_err, const rom_image_t *rom);
// Power-on: DRAM reads zeros (deterministic, where real DRAM comes up
// indeterminate), and the code cached from the old contents goes.  NULL-safe.
void memory_map_power_on(memory_map_t *mem);
// Load a saved map over one as built: RAM (memory_map_checkpoint's block).
void memory_map_load(memory_map_t *mem, checkpoint_t *checkpoint);

void memory_map_delete(memory_map_t *mem);

// The fast-path globals (g_page_table, the SoA arrays, the logpoint counts,
// g_address_mask, the CPU hooks, g_mmu, the translation, the bus-error window)
// are ALIASES of one memory map's own state: the map selected here.
// memory_map_init selects the map it creates, so the machine under
// construction builds into its own map; the install step selects the active
// machine's (NULL clears every alias).  A map that is not selected keeps its
// state, and deleting it touches no alias.
void memory_map_select(memory_map_t *mem);

// What the main CPU hangs on its map (the PowerPC front end): see
// g_user_soa_reserved, g_mem_map_changed and g_mem_logical_xlate below.
typedef struct memory_cpu_hooks {
    bool user_soa_reserved;
    void (*map_changed)(void);
    uint32_t (*logical_xlate)(void *ctx, uint32_t addr, bool *ok);
    // The map was selected: the CPU's process-wide translation caches describe
    // whichever map was selected before, so they start over.
    void (*selected)(void *ctx);
    void *ctx; // passed to logical_xlate and selected
    // Plant device entries in the physical (real-mode) view as well as in the
    // CPU's logical fills (g_mem_dev_entries_phys).
    bool dev_entries_phys;
    // The physical decode changed (memory_decode_changed): drop the CPU's own
    // translation caches that may describe it.  NULL: the CPU keeps none the
    // fast-path arrays do not cover.
    void (*decode_changed)(void *ctx);
} memory_cpu_hooks_t;
void memory_map_set_cpu_hooks(memory_map_t *mem, const memory_cpu_hooks_t *hooks);

// The machine's 68K PMMU state (g_mmu: the 68030's, the MC68851's, or the
// one over the 68040's register file), which the fast and slow paths below
// drive directly: state of the map, aliased while it is selected.  What the
// rest of the core asks of an MMU goes through mem_translate_if_t instead.
void memory_map_set_pmmu(memory_map_t *mem, struct mmu_state *mmu);

// === Address translation: one interface for every MMU kind ===
//
// Whoever owns the machine's MMU installs its translation on the memory map:
// the 68K PMMUs and the 68040's MMU (mmu.c), the Lisa's segment MMU
// (lisa_mmu.c), the PowerPC MMU (ppc.c).  The debugger, the memory
// inspector and the CPU cores ask the interface (memory_translate_if) rather
// than test which MMU global is set.  A map with none installed translates
// nothing: logical is physical.

// An MMU that owns the bus: it translates, routes and raises the bus errors
// of every access the fast path misses (the Lisa's segment MMU, whose
// fast-path arrays stay empty), and answers the debugger's side-effect-free
// reads and writes itself.  `size` is 1, 2 or 4.
typedef struct mem_bus_owner {
    uint32_t (*read)(void *ctx, uint32_t addr, unsigned size, bool supervisor);
    void (*write)(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value);
    uint32_t (*debug_read)(void *ctx, uint32_t addr, unsigned size, bool supervisor);
    bool (*debug_write)(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value);
    uint32_t (*debug_read_phys)(void *ctx, uint32_t phys, unsigned size, bool *ok);
} mem_bus_owner_t;

// What an MMU answers.  Every member but `translate` may be NULL / 0.
typedef struct mem_translate_if {
    void *ctx;
    // Side-effect-free: the physical address `logical` reaches for an access
    // by `supervisor`, on the instruction side when `fetch` (the 68040's ITT
    // registers, the PowerPC's IBATs).  True with *phys on a valid
    // translation (identity while the MMU is off).  *space (may be NULL) is
    // NULL for main memory, or names the MMU's other physical space ("io",
    // "rom", "special" on the Lisa), which has no physical address here.  An
    // MMU whose translation follows its own context rather than a privilege
    // bit (the PowerPC's MSR) ignores `supervisor`.
    bool (*translate)(void *ctx, uint32_t logical, bool supervisor, bool fetch, uint32_t *phys, const char **space);
    // Whether a paged translation the guest switches on and off is on now
    // (an enabled 68K PMMU or 68040 MMU): the debugger then shows logical and
    // physical addresses side by side, and watches the physical pages behind
    // a logical logpoint.  NULL: never (the Lisa's segments, the PowerPC).
    bool (*paging_on)(void *ctx);
    // Optional: the mapping of the guest's Macintosh world whatever context
    // the CPU is in now (the PowerPC: the user data context its 68K emulator
    // runs in).  NULL: the MMU has no such second view.
    bool (*translate_world)(void *ctx, uint32_t logical, uint32_t *phys);
    // Optional, for an MMU with contexts (the Lisa's): set the view the
    // debugger's reads go through -- MEM_VIEW_CPU, MEM_VIEW_PHYSICAL or a
    // context number from 0 -- returning the previous one.
    int (*debug_view)(void *ctx, int view);
    // Optional, for an MMU whose machine has a Macintosh world only part of
    // the time (the Lisa's: under MacWorks): whether it has one now.  NULL:
    // the machine is a Macintosh.
    bool (*mac_world)(void *ctx);
    // Optional: the map was selected (true) or another one was (false).
    void (*selected)(void *ctx, bool selected);
    // Optional: the MMU owns the bus (above).
    const mem_bus_owner_t *bus;
    uint32_t flags; // MEM_XLATE_*
} mem_translate_if_t;

// memory_debug_read_* reads physical memory, not through this translation:
// a logical debug read translates first (the PowerPC).  Clear: the debug
// reads are logical already (the 68K MMUs, the Lisa's).
#define MEM_XLATE_DEBUG_READS_PHYSICAL (1u << 0)
// The views mem_translate_if_t.debug_view takes besides a context number.
#define MEM_VIEW_CPU      (-1) // what the CPU sees now (the default)
#define MEM_VIEW_PHYSICAL (-2) // main memory by physical address

// The 68000's predecoded executor must not run under this MMU (one that owns
// the bus: every access must reach its slow path).
#define MEM_XLATE_NO_PREDECODE (1u << 1)

// Install (a copy of) `xif` as `mem`'s translation; NULL removes it.
void memory_map_set_translate(memory_map_t *mem, const mem_translate_if_t *xif);

// The selected map's translation, or NULL when it has none.
const mem_translate_if_t *memory_translate_if(void);

// The selected map's answer for `logical` (mem_translate_if_t.translate);
// identity, valid, main memory, when the map has no translation.
bool memory_translate(uint32_t logical, bool supervisor, bool fetch, uint32_t *phys, const char **space);

// Whether the selected map's MMU has paging switched on (paging_on).
bool memory_paging_on(void);

// Whether the 68000's predecoded executor may run under the selected map's
// MMU (not one flagged MEM_XLATE_NO_PREDECODE).
bool memory_predecode_ok(void);

void memory_map_checkpoint(memory_map_t *restrict mem, checkpoint_t *checkpoint);

// === Address decode: claims ===
//
// A board, a card or a bus owner declares once, at construction, the range of
// physical addresses it can ever decode -- a CLAIM -- with a pure function
// that says what one page decodes to now, for each direction.  The page table
// is a cache of those answers: registering a claim, and every change of an
// owner's registers it reports (memory_decode_changed), marks the range
// UNRESOLVED, and the next lookup of a page (memory_phys_page and the memory
// core's own paths) asks the claims again.  Nothing is resolved during a
// build, and nothing fills the fast-path arrays there: they fill from the
// resolved entries as the guest touches its pages.
//
// Claims stack by level: 2 (an overlay), 1 (the board's memory and devices,
// the cards), 0 (a bus's empty-slot window).  For a page each level's one
// covering claim is asked, highest first; a side it DECLINES falls through
// to the next level, and a side every level declines is empty.  Two claims
// of one level may not overlap.
//
// Every entry of the page table is such an answer: nothing writes an entry
// but the resolution of the claims (memory_map_add is a claim too).

// What a claim answers for one direction of one page.  Zero-initialised means
// DECLINED: the next lower level is asked.
typedef enum { DECODE_DECLINED = 0, DECODE_EMPTY, DECODE_HOST, DECODE_DEVICE } decode_kind_t;
typedef struct decode_side {
    uint8_t kind;
    uint8_t *host; // DECODE_HOST: the host page
    const memory_interface_t *dev; // DECODE_DEVICE: handlers,
    void *dev_context; //   context
    uint32_t base_addr; //   and mapping base (subtracted before the handler)
} decode_side_t;

// One claim.  `resolve` fills the read and the write side of one page: a pure
// function of the owner's registers and parameters.  The legal pairs are
// host/host (the same page, or a split page), host/empty (ROM),
// device/device (the same device) and empty/empty.
//
// `cpu_decode`, optional, is the CPU's address decode as a function of the
// owner's state: the mask every guest access is reduced by before the
// page-table lookup (g_address_mask) and the bus-error window, each given
// the board's values (the map's span and the window it was built with) to
// change or keep.  NULL for every owner but those whose decode a mode line
// changes (the Macintosh II's AMU in 24-bit mode, the LC's map select).  It
// is read when the claim is registered and again on memory_decode_changed
// and memory_cpu_decode_changed; the page table keeps its span either way.
typedef struct decode_claim {
    void *owner;
    uint32_t base, size; // the most the owner can ever decode (page-aligned)
    uint8_t level; // 0 empty-slot window, 1 board and cards, 2 overlay
    void (*resolve)(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr);
    void (*cpu_decode)(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win);
    const char *name; // for the overlap assertion and diagnostics
} decode_claim_t;

#define DECODE_LEVELS 3

// Register a claim on the map being built.  Marks its range unresolved.
void memory_claim(memory_map_t *mem, const decode_claim_t *claim);

// A claim of host memory that never changes: [base, base + size) shows
// `host_size` bytes from `host`, mirrored across the window, read-only or
// read-write.  The map owns the claim's state.
void memory_claim_host(memory_map_t *mem, uint32_t base, uint32_t size, uint8_t *host, uint32_t host_size,
                       bool writable, uint8_t level, const char *name);

// An owner's decode over [base, base + size) changed (a register write, an
// overlay line): the range is unresolved again, and the device-page
// descriptors, the fast-path arrays and the CPU's own translation caches
// that may describe it are dropped.  Idempotent; order-independent.
void memory_decode_changed(memory_map_t *mem, uint32_t base, uint32_t size);

// An owner's cpu_decode answer changed and no page's decode did (a mode line
// that only narrows the address bus): the CPU's mask and bus-error window are
// read again.
void memory_cpu_decode_changed(memory_map_t *mem);

// === Operations ===

// A device at [addr, addr + size): a level-1 claim of the pages it covers,
// both directions resolved to `iface` with `device` as context and offsets
// from `addr`.  Like every claim it is registered while the machine is built,
// and a memory_decode_changed over its pages leaves them decoding the device.
void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *device);

// Latch a deferred bus error for the access at `addr` -- unless one is
// already pending -- and end the sprint so the CPU takes it.  `supervisor`
// picks the data-space function code; a non-zero `snapshot_size` also
// snapshots the 68K register file for an MMU fault of that width.  True when
// this call latched it (the caller then says whether it is a PMMU fault:
// g_bus_error_is_pmmu).  The slow paths, memory_signal_bus_error and the Lisa
// MMU all latch through it.
bool memory_bus_error_latch(uint32_t addr, bool is_read, bool supervisor, unsigned snapshot_size);

// Latch a deferred bus error for a DEVICE-decoded access the hardware
// terminates with a transfer error.  The CPU seam delivers it at the sprint
// boundary (68k bus error / 601 machine check).  No-op while an inspection
// access is in flight, so `memory.peek` of such a window never perturbs the
// guest.
//
// What this models is a BUS TIMEOUT, not a decode failure: on real hardware
// no chip "returns" a bus error.  A cycle completes only if some responder
// asserts acknowledge (/DSACK on 68020/030, /TA on 68040); if none does, the
// glue's watchdog fires and asserts the error instead.  Hence the two
// distinct behaviours a machine must choose between for an address with no
// chip behind it, per the address-map legend in Guide to the Macintosh Family
// Hardware 2e p.121:
//
//   * DECODED but unpopulated ("light-shaded: decoded but might not be
//     used") — the decoder acknowledges anyway, the cycle completes, and the
//     data bus floats to the pull-ups.  Reads return $FF; NO fault.  This is
//     what m68k_board_desc_t.io_unmapped_read models.
//   * NOT DECODED ("unshaded") — nothing acknowledges, the watchdog times
//     out, bus error.  This is what bus_err_lo/bus_err_hi model for whole
//     regions, and what THIS function models for an individual device window
//     whose responder is absent on a particular model.
//
// Documented watchdogs: IIfx OSS "bus time-out logic" (DSACK asserted only
// for the shaded I/O spaces); Q900/950 Relayer 15.5 us @ 33 MHz, 20.5 us
// @ 25 MHz; AV MCA 16 us, 32 us in NuBus space; PDM AMIC 40 us; NuBus
// 25.6 us.  Callers today: the PDM's BART slot windows (empty slot), the
// IIfx FMC/RPU probe windows, and the 660AV's absent MUNI — the AV devnote
// states it outright ("if the CPU, PSC, or MUNI does not respond to a cycle
// start signal within a critical time, the MCA ... issues a bus error").
void memory_signal_bus_error(uint32_t addr, bool write);

// True when an unanswered access at `addr` should raise a bus error rather
// than float to $FF: inside the installed map's bus-error window.  The window
// is a BUS property, so it applies with the MMU on or off -- see memory.c.
bool memory_addr_faults_when_unmapped(uint32_t addr);

void memory_map_print(memory_map_t *mem);

// Write what every physical page of `mem` (the selected map) decodes to, as
// comparable text: runs of pages named by what backs them (RAM, ROM, other
// host buffers and devices by the order they are first met), never by host
// address.  A debug and test facility (machine.memory.decode_dump).
void memory_decode_dump(memory_map_t *mem, FILE *f);

// Host pointer to guest RAM byte `addr`: exactly mem->image + addr.  Never
// NULL for a live map; no bounds check and no address folding (the caller
// keeps addr inside installed RAM).  The image is heap-aligned, so the
// pointer has addr's alignment -- an even addr may be read as uint16_t.
// The bytes are guest (big-endian) order.
uint8_t *ram_native_pointer(memory_map_t *ram, uint32_t addr);

// Installed RAM size in bytes (e.g. 0x100000 for a 1 MB Plus).
uint32_t memory_ram_size(memory_map_t *mem);

// Return the filename of the currently loaded ROM, or NULL if none.
// A number for the map, unique in the process (never 0): what a cache of
// something derived from one map's contents keys on, where the map's
// address could be reused by the next one.
uint64_t memory_map_serial(memory_map_t *mem);
const char *memory_rom_filename(memory_map_t *mem);

// Direct accessors for the ROM region. The returned pointer is owned by the
// memory map and valid for its lifetime: the ROM is filled at construction
// and never replaced.
const uint8_t *memory_rom_bytes(memory_map_t *mem);
uint32_t memory_rom_size(memory_map_t *mem);

uint32_t memory_read(unsigned int size, uint32_t addr);

void memory_write(unsigned int size, uint32_t addr, uint32_t value);

// The plain layout of the unit tests' maps, as claims: RAM read-write from 0,
// and the ROM read-only over [rom_start_addr, rom_region_end), repeating every
// 2 * rom_size from rom_start_addr with the other half of each cycle empty
// (the Plus's A17 decode).
void memory_populate_pages(memory_map_t *mem, uint32_t rom_start_addr, uint32_t rom_region_end);

// === Page Table ===

#define MEM_PAGE_SHIFT 12
#define MEM_PAGE_SIZE  (1 << MEM_PAGE_SHIFT) // 4096
#define MEM_PAGE_MASK  (MEM_PAGE_SIZE - 1) // 0xFFF

// Each page maps to direct host memory or to a device handler.  Host memory
// has two sides: the page reads `host_rd` and writes `host_wr`.  They are the
// same page for RAM; ROM has no write side (writes are dropped); a SPLIT page
// reads one host page and writes another (the ROM overlay: ROM read, RAM
// written).  Every path that turns an entry into a host pointer names the
// direction it takes -- reading `host_rd` for a write is how a write to an
// overlaid page once landed in the ROM image.
typedef struct page_entry {
    uint8_t *host_rd; // non-NULL: reads come from this host page
    uint8_t *host_wr; // non-NULL: writes go to this host page (the page is writable)
    const memory_interface_t *dev; // non-NULL: device-mapped I/O
    void *dev_context; // opaque device context for dev callbacks
    uint32_t base_addr; // base address of device mapping (subtracted before calling dev)
    uint8_t unresolved; // the claims have not been asked since the decode changed
} page_entry_t;

// The selected map's entry for physical page `page`, or NULL past its end:
// the one way outside the memory core reads the page table.
page_entry_t *memory_phys_page(uint32_t page);

// The host byte physical address `phys` reads, from the page table: NULL
// where no host memory decodes it (a device page, or nothing).  With
// `writable` non-NULL, also whether a store may go to that same byte (false
// on ROM, and on a split page, whose write side is elsewhere).  What the
// 68K MMUs' table walks and fills, and bus masters with no translation of
// their own, see of physical memory.
uint8_t *memory_phys_host(uint32_t phys, bool *writable);

// Physical reads and writes of host memory through the page table, big-endian,
// with no fast-path or device side effect: 0 where nothing host-backed
// decodes a byte; a write is all or nothing (false: some byte is not writable
// host memory, and nothing was written).  A bus master's view (the IIfx's
// SCSI DMA, the AV's DSP and sound, the dma_mem physical port) and the
// debugger's literal physical access.
uint8_t memory_phys_read8(uint32_t phys);
uint16_t memory_phys_read16(uint32_t phys);
uint32_t memory_phys_read32(uint32_t phys);
bool memory_phys_write8(uint32_t phys, uint8_t value);
bool memory_phys_write16(uint32_t phys, uint16_t value);
bool memory_phys_write32(uint32_t phys, uint32_t value);

// Global address mask and page count (set by memory_map_init).  The page
// table itself is private to memory.c: memory_phys_page reads it.
extern uint32_t g_address_mask; // 0x00FFFFFF for 24-bit, 0xFFFFFFFF for 32-bit
extern uint32_t g_page_count; // total number of pages in the current page table

// SoA (Struct-of-Arrays) fast-path page tables.
// Each entry stores an adjusted host address: (uintptr_t)host - page_guest_base
// so that (uint8_t *)(entry + masked_addr) yields the correct host pointer directly.
// Zero entry = slow path (device I/O, unmapped, or MMU miss).
extern uintptr_t *g_supervisor_read; // supervisor-mode read mapping
extern uintptr_t *g_supervisor_write; // supervisor-mode write mapping (RAM only)
extern uintptr_t *g_user_read; // user-mode read mapping
extern uintptr_t *g_user_write; // user-mode write mapping
// A CPU-private logical write table outside the four SoA arrays (the
// PowerPC MMU's supervisor-translated fills), NULL when there is none: a
// code-page mark strips its entries for the page like theirs.
extern uintptr_t *g_mem_extra_write;

// SoA population tracking: the selected map lists the page indices written
// into the SoA arrays since the last invalidation.  Every writer of a
// fast-path entry outside a plain layout fill calls tlb_track_page (after the
// store); memory_soa_invalidate -- the PMMU's TLB flush -- then zeroes just
// those entries, or all four arrays when the list outgrew its capacity.
void tlb_track_page(uint32_t page_index);
void memory_soa_invalidate(void);

// Active pointers switched per sprint based on SR.S bit.  The pair is the
// function code of the access in flight, not just the CPU's mode: MOVES
// points it at the SFC/DFC's arrays for the duration of its one access
// (cpu_ops.h).  That is why the slow paths take "supervisor" from which pair
// is active rather than from SR.S -- it is the access's own FC.
extern uintptr_t *g_active_read;
extern uintptr_t *g_active_write;

// Deferred bus error: slow paths signal unmapped MMU accesses by setting
// the pending flag AND zeroing *g_bus_error_instr_ptr, which forces the
// CPU decoder loop to exit after the current instruction completes.
// The bus error exception is then processed outside the hot loop.
extern bool g_bus_error_pending; // false=none, true=pending
extern uint32_t g_bus_error_address; // faulting logical address
extern bool g_bus_error_rw; // true=read, false=write
extern uint32_t g_bus_error_fc; // FC of the faulting access (1=user-data, 5=super-data)
extern bool g_bus_error_is_pmmu; // true=PMMU descriptor fault (retry), false=bus timeout (skip)
extern bool g_bus_error_is_address; // 68000 only: odd-address word/long operand access (vector 3, I/N clear)
// The 68K register file (d[8] then a[8]) of the PMMU CPU running the current
// sprint (set by cpu_run_sprint, NULL for the 68000), and a copy of it taken
// when the instruction's first MMU fault is latched.  exception_bus_error_retry
// restores from the copy what the op body changed after the fault (see there).
extern uint32_t *g_bus_fault_regfile;
extern uint32_t g_bus_fault_regs[16];
extern bool g_bus_fault_regs_valid;
extern unsigned g_bus_fault_size; // bytes of the access that faulted (with the copy)
extern uint32_t *g_bus_error_instr_ptr; // points to decoder's instruction counter

// The running sprint's state shared with the slow paths: the one channel
// between the scheduler, which owns its contents -- it sets them up at each
// sprint's start and harvests them at its end -- and the memory slow paths
// and CPU exception paths that charge the sprint from inside it.  Nothing
// outside a sprint may rely on it (burndown is NULL there).  The storage is
// in memory.c.
//
// I/O cycle penalty: tracks extra bus wait-state cycles for I/O accesses.
// Penalty cycles are converted to phantom instructions that burn sprint burndown,
// causing I/O-heavy sprints to end sooner and keeping event timing accurate.
// The CPI is the scheduler's *effective* CPI in x256 fixed point (cpi << 8
// unless accelerated mode lowered it), so penalties convert at the same rate
// the sprint accounts cycles. cpi_x256 == 0 disables the mechanism.
typedef struct sprint_io {
    uint32_t *burndown; // points to the scheduler's sprint_burndown during a sprint, else NULL
    uint32_t cpi_x256; // effective CPI for conversion, x256 (0 = disabled)
    uint32_t penalty_remainder; // sprint-time alias of the scheduler's io_penalty_remainder (x256 cycles)
    uint32_t phantom_instructions; // phantom instructions consumed this sprint
    uint32_t stall_owed; // sprint-time alias of the scheduler's io_stall_slots
    // Slots the running sprint planned but will not spend: something ended it
    // at this instruction boundary (an exception, a STOP, a trace step).  The
    // scheduler takes them off the sprint, so neither the clock nor the
    // instruction count advances for them -- time the CPU did not run.
    uint32_t unrun_slots;
    // E-sync timebase (see "VIA E-clock synchronization" below)
    uint64_t base_cycles; // scheduler cpu_cycles at sprint start
    uint32_t frac_x256; // sub-cycle remainder at sprint start (x256)
    uint32_t total_slots; // sprint slot budget at sprint start
    uint32_t esync_period_x256; // E period in CPU cycles x256 (0 = unset)
} sprint_io_t;

extern sprint_io_t g_sprint_io;

// End the running sprint at the current instruction boundary.  Always this,
// never a bare `*instructions = 0`: the bare store left the slots in the
// sprint's plan, so the scheduler advanced the clock and counted instructions
// all the way to the next event while the CPU did nothing -- a stall as long
// as the gap to whatever event came next.
static inline void memory_end_sprint(uint32_t *instructions) {
    if (instructions) {
        g_sprint_io.unrun_slots += *instructions;
        *instructions = 0;
    }
}

// --- VIA E-clock synchronization --------------------------------------------
//
// 6522 VIA accesses are synchronized to the 783.360 kHz E clock on real
// hardware: an access completes at the next E boundary, so back-to-back
// polling loops (`TST.B (VIA); DBF`) lock to one access per E period
// (1.2766 us) independent of CPU speed — the ROMs' pre-calibration timebase
// (1-E "pipelined" model, settled against a real IIsi chime recording).
// Ranges flagged `esync` charge this phase-accurate penalty instead of a
// fixed cycle count.  The timebase it needs is in g_sprint_io (base_cycles,
// frac_x256, total_slots, esync_period_x256).

// Pure math: cycles from `now_cycles` to the next E boundary, in (0, E].
// Fixed-point x256 grid keeps the boundary sequence exact for non-integer
// cycles-per-E machines (25 MHz -> 31.91 cycles). Rounds UP to whole cycles
// so an access always lands on/just past its boundary — never before it
// (round-to-nearest could yield 0 and let two accesses share a boundary);
// the overshoot self-corrects because every access re-aims at the absolute
// grid, keeping the long-run rate exact. Deterministic.
static inline uint32_t memory_esync_penalty_cycles(uint64_t now_cycles, uint32_t period_x256) {
    uint32_t phase_x256 = (uint32_t)((now_cycles << 8) % period_x256);
    uint32_t pen_x256 = period_x256 - phase_x256; // (0, period]
    return (pen_x256 + 255) >> 8; // ceil to whole cycles
}

// Largest penalty one access may charge, in cycles (see memory_io_penalty).
#define MEMORY_IO_PENALTY_MAX ((UINT32_MAX >> 8) - 0x10000u)

// Apply an I/O bus cycle penalty (extra_cycles beyond the CPI baseline).
// Called from machine I/O dispatchers (e.g. SE/30) in the slow path only.
// The remainder accumulates x256 cycles so fractional effective CPIs
// (accelerated mode) convert without losing sub-slot penalty time.
static inline void memory_io_penalty(uint32_t extra_cycles) {
    if (__builtin_expect(g_sprint_io.cpi_x256 == 0, 0))
        return; // penalties disabled
    if (__builtin_expect(g_sprint_io.burndown == NULL, 0))
        return; // outside a sprint (an inspection access): never touches guest timing
    // Saturate so the x256 shift and the add stay inside 32 bits (the
    // remainder is already under one CPI, < 2^16).  Real penalties are tens
    // of cycles; the cap is ~16M.
    if (__builtin_expect(extra_cycles > MEMORY_IO_PENALTY_MAX, 0))
        extra_cycles = MEMORY_IO_PENALTY_MAX;
    g_sprint_io.penalty_remainder += extra_cycles << 8; // whole cycles onto the x256 grid
    uint32_t burn = g_sprint_io.penalty_remainder / g_sprint_io.cpi_x256;
    if (__builtin_expect(burn > 0, 1)) {
        g_sprint_io.penalty_remainder -= burn * g_sprint_io.cpi_x256;
        uint32_t *bp = g_sprint_io.burndown;
        // A stall longer than what is left of the sprint runs on past the
        // sprint's end (the event there fires on time, the CPU is still
        // stalled): the slots past it are owed to the next sprint, not lost.
        uint32_t take = (*bp > burn) ? burn : *bp;
        g_sprint_io.phantom_instructions += take;
        g_sprint_io.stall_owed += burn - take;
        *bp -= take;
    }
}

// Charge an E-synchronized access: stall until the next E boundary.
// "Now" is reconstructed from sprint progress (slots consumed x effective CPI
// plus the sprint's carried sub-cycle fraction, on top of the base cycles —
// mirroring the scheduler's current_cpu_cycles); earlier penalties in the
// same sprint have already burned slots, so consecutive E-synced accesses see
// advancing time and lock to the boundary grid. Sub-CPI phase jitter (< one
// CPI slot) is inherent to the slot quantization and irrelevant against the
// >=20-cycle E period; the long-run rate is exact.
static inline void memory_io_esync_penalty(void) {
    if (__builtin_expect(g_sprint_io.cpi_x256 == 0, 0) || g_sprint_io.esync_period_x256 == 0)
        return; // penalties disabled / E grid not configured
    uint64_t now = g_sprint_io.base_cycles;
    uint32_t *bp = g_sprint_io.burndown;
    if (bp) {
        // Slots given back by an early sprint end are not time (as in
        // current_cpu_cycles)
        uint32_t used = g_sprint_io.total_slots - *bp;
        used -= g_sprint_io.unrun_slots < used ? g_sprint_io.unrun_slots : used;
        now += ((uint64_t)used * g_sprint_io.cpi_x256 + g_sprint_io.frac_x256) >> 8;
    }
    memory_io_penalty(memory_esync_penalty_cycles(now, g_sprint_io.esync_period_x256));
}

// Bus cycles a 68040 read of a cache-inhibited RAM page costs beyond the CPI
// (0 = not priced: such pages read on the fast path like any other).  The
// machine sets it from its memory controller's single-read time; the 040 MMU
// keeps those pages off the read fast path while it is non-zero.
extern uint32_t g_uncached_read_cycles;

// === Data-cache lines held over device pages ===
// The CPUs here have no data cache: RAM is always current, and a device sees
// each store as it is made.  The exception is a line the cache allocates
// without reading it -- a PowerPC dcbz on a cacheable (W=0, I=0) mapping of a
// device.  The hardware then holds the zeroed line in the cache, the guest's
// stores fill it there, and the device sees the whole line at a dcbst or
// dcbf, or when it is evicted.  ATI's Rage Pro driver streams host data this
// way: one dcbz of a HOST_DATA line, then stmw and dcbst for every line of
// the transfer (a dcbst leaves the line valid), so the card takes each as a
// 32-byte burst.  Written straight through, the zeros would reach the card
// as data.
//
// The CPU owns a small fully-associative set of such lines (its storage, so
// a checkpoint carries it); g_mem_lines points at it while any is held.
// Device accesses that fall in a held line are served from it, and a store
// makes it dirty; a dirty line reaches its device as one write_line.  The
// cache holds 1024 lines; MEM_LINES is what any fill pattern holds over
// devices at once, and past it the least recently used line is evicted.
#define MEM_LINE_SIZE 32u
#define MEM_LINES     8u
typedef struct mem_line {
    uint32_t phys; // line-aligned physical address
    uint32_t ea; // the effective address the CPU allocated it at (dcbst/dcbf/dcbi match it)
    uint32_t held;
    uint32_t dirty; // stored to since it last went out
    uint32_t aged; // a sprint ended with the line idle (memory_lines_age)
    uint32_t used; // the set's clock at its last use (LRU)
    uint8_t bytes[MEM_LINE_SIZE]; // the line's contents, in address order
} mem_line_t;
typedef struct mem_lines {
    uint32_t count; // lines held
    uint32_t clock;
    mem_line_t line[MEM_LINES];
} mem_lines_t;
extern mem_lines_t *g_mem_lines;
// dcbz: hold the zeroed (dirty) line at `phys`, allocated at `ea`, in `set`.
void memory_line_hold(mem_lines_t *set, uint32_t phys, uint32_t ea);
// dcbst: write the line held at `ea` to its device if dirty; it stays held.
void memory_line_clean(uint32_t ea);
// dcbf: write it if dirty and release it.
void memory_line_flush(uint32_t ea);
// dcbi: release it without writing.
void memory_line_drop(uint32_t ea);
// Release every line, writing none (a reset).
void memory_lines_drop_all(mem_lines_t *set);
// A sprint ended: a line left idle through two sprint ends is flushed,
// standing in for the eviction that eventually writes back a line the guest
// never flushes.  A store into the line or a dcbst of it counts as use.
void memory_lines_age(void);

// Slow-path diagnostics (memory.slowpath_count / .slowpath_hist): accesses
// taken through the slow path since process start, and a histogram of them by
// address bucket (memory.c's MEM_SLOWPATH_BUCKET).  Every slow path
// increments the count, which makes it the exactness guard of the predecoded
// cores' elided memory forms.
extern uint64_t g_mem_slowpath_count;
extern uint64_t g_mem_slowpath_hist[32];

// Slow-path handlers for device I/O, unmapped, or MMU TLB miss accesses
uint8_t memory_read_uint8_slow(uint32_t addr);
uint16_t memory_read_uint16_slow(uint32_t addr);
uint32_t memory_read_uint32_slow(uint32_t addr);
void memory_write_uint8_slow(uint32_t addr, uint8_t value);
void memory_write_uint16_slow(uint32_t addr, uint16_t value);
void memory_write_uint32_slow(uint32_t addr, uint32_t value);
// `len` byte writes from `addr` up, each as memory_write_uint8_slow makes it.
void memory_write_bytes_slow(uint32_t addr, const uint8_t *bytes, uint32_t len);

// Side-effect-free reads for debug/inspection commands (memory.peek/.dump,
// find.*): translate via mmu_translate_checked, read host RAM/ROM or dispatch
// the device read, return all-ones for unmapped/invalid, and NEVER fault,
// touch the SoA cache, or latch g_bus_error_pending.  See memory.c.
uint8_t memory_debug_read_uint8(uint32_t addr);
uint16_t memory_debug_read_uint16(uint32_t addr);
uint32_t memory_debug_read_uint32(uint32_t addr);
// Side-effect-free read of `size` (1, 2 or 4) bytes at a PHYSICAL address,
// straight from the physical page table (host RAM/ROM or a device read).
// *ok is false for unmapped addresses, and on the Lisa, whose three physical
// spaces (RAM, I/O, boot ROM) are not in the page table.  Big-endian.
uint32_t memory_debug_read_phys(uint32_t phys, unsigned size, bool *ok);
// Bulk equivalent of len consecutive memory_debug_read_uint8 calls, but copies
// contiguous host-backed spans with memcpy.  Same result, far cheaper for RAM.
void memory_debug_read_block(uint32_t addr, uint8_t *dst, uint32_t len);

// Side-effect-free writes for memory.poke: write host RAM (if writable) or
// dispatch the device write; drop ROM/unmapped silently; never fault or latch
// g_bus_error_pending.  Returns true if the value landed.
bool memory_debug_write_uint8(uint32_t addr, uint8_t value);
bool memory_debug_write_uint16(uint32_t addr, uint16_t value);
bool memory_debug_write_uint32(uint32_t addr, uint32_t value);

// === Memory Logpoint Support ===
// When a memory logpoint covers a page, its SoA entries are forced to zero so
// every access routes through the slow path.  The slow path then consults the
// logpoint hook (installed by debug.c) and emits a log line.  The fast path
// is unchanged — no comparisons or branches added — so this feature has zero
// cost when no memory logpoints are set.

// Per-page memory-logpoint reference count.  Non-zero entries indicate pages
// whose SoA fast-path must stay at 0 (force slow path). Allocated alongside the
// page tables in memory_map_init.
extern uint16_t *g_mem_logpoint_page_count;

// Per-physical-page memory-logpoint reference count.  Non-zero entries mean
// "any logical alias mapping to this physical page must stay on the slow
// path so the logpoint fires regardless of which alias the CPU uses."
// Indexed by physical page number.  mmu_fill_soa_entry consults both arrays.
extern uint16_t *g_mem_logpoint_phys_page_count;

// The rule above for every writer of a direct (identity) fast-path entry:
// called after the writer fills page `p`, it puts the page's SoA entries
// back to 0 when a memory logpoint watches it -- logically or, the fill
// being an identity one, physically -- so the hook keeps firing after a
// machine re-maps the page (ROM overlay, reset, a memory controller's bank
// set-up).  Two loads when nothing is armed.
// Zero the four fast-path entries of page `p` (each table that exists).
static inline void memory_soa_clear_page(uint32_t p) {
    if (g_supervisor_read)
        g_supervisor_read[p] = 0;
    if (g_supervisor_write)
        g_supervisor_write[p] = 0;
    if (g_user_read)
        g_user_read[p] = 0;
    if (g_user_write)
        g_user_write[p] = 0;
}

static inline void memory_logpoint_guard_page(uint32_t p) {
    if (!((g_mem_logpoint_page_count && g_mem_logpoint_page_count[p]) ||
          (g_mem_logpoint_phys_page_count && g_mem_logpoint_phys_page_count[p])))
        return;
    memory_soa_clear_page(p);
}

// Hook invoked by the slow path on logpoint pages.  is_write=true on writes.
// Installed by debug.c.  NULL means no hook (skip check).
typedef void (*memory_logpoint_hook_t)(uint32_t addr, unsigned size, uint32_t value, bool is_write);
extern memory_logpoint_hook_t g_mem_logpoint_hook;

// When true, the user SoA arrays are owned by an architecture MMU front
// end that fills them with LOGICAL (translated) mappings — the generic
// identity-restore paths (rebuild_soa_page, logpoint uninstall) must not
// plant identity entries in them.  Set by machines whose main CPU keeps
// translated fills in the user arrays (the PPC 601); 68K machines leave
// it false and keep the classic all-four-arrays behavior.
extern bool g_user_soa_reserved;

// Optional notification that the SoA fast-path shape changed outside the
// owning CPU's control (memory logpoint install/uninstall): CPU-side
// translation caches (fetch windows, TLBs) must drop entries that could
// bypass the slow path.  NULL when no CPU registered one.
// Fired whenever the PHYSICAL MAP changes shape: a device window claimed or
// released, a host region registered, or a logpoint installed or removed.
// CPU-side fetch caches (g_ftlb, g_ppc_fetch) hold raw HOST POINTERS that
// bypass the SoA arrays, so zeroing an SoA entry is not enough to evict them.
// It used to be named g_mem_fastpath_changed and was fired only from the four
// logpoint sites, which left those caches holding pointers into a window that
// had since been remapped.
extern void (*g_mem_map_changed)(void);

// Current-context logical→physical translation for machines whose data
// translation lives outside g_mmu (the PPC 601 front end).  Used by the
// logpoint slow path to resolve the backing of a logically-watched page
// that arrives with its LOGICAL address (ppc_dxlate_slow keeps the EA for
// watched plain-RAM pages instead of rewriting it to physical).  Must be
// side-effect-free; *ok=false → treat as identity.  NULL on 68K machines.
// Called with g_mem_logical_xlate_ctx.  Alias of the selected map's hooks.
extern uint32_t (*g_mem_logical_xlate)(void *ctx, uint32_t addr, bool *ok);
extern void *g_mem_logical_xlate_ctx;

// Force/unforce the slow path for a page range (caller in debug.c).
// Each page in [start_page, end_page] (inclusive) has its reference count
// adjusted; if the count becomes non-zero the SoA entries are zeroed, and if
// it returns to zero they are restored from the page table.
void memory_logpoint_install(uint32_t start_page, uint32_t end_page);
void memory_logpoint_uninstall(uint32_t start_page, uint32_t end_page);

// Same as install/uninstall above, but for physical pages.  On install, every
// currently-populated SoA entry is invalidated so that new accesses re-walk
// the MMU and get suppressed by mmu_fill_soa_entry's physical-page check.
// On uninstall, the SoA stays empty and will refill lazily on next access.
void memory_logpoint_install_phys(uint32_t start_page, uint32_t end_page);
void memory_logpoint_uninstall_phys(uint32_t start_page, uint32_t end_page);

// === Code-page coherence (predecoded interpreter cores) ===
// A predecoded instruction cache (src/core/cpu/predecode.c) keeps a derived
// image of guest code per 4 KB *host* page.  Keeping it honest costs nothing
// on the fast path: a page that holds a block is a "code page", and its
// WRITE SoA entries are suppressed (zeroed, and refused by every refill
// site) so any store into it takes the slow path, which invalidates the
// cached entries before completing the write.  Direct host-memory writers
// (DMA engines, debug pokes, ROM installs) report through
// memory_host_written().  The template is the memory-logpoint machinery
// above; see docs/internals/core/cpu/predecode.md.

// A host byte range that may carry code pages: region 0 is the flat
// RAM+ROM image of the current memory map; unit tests register their own
// buffers.  Marks are one byte per 4 KB page of the region.
#define MEM_CODE_REGIONS_MAX 4
typedef struct mem_code_region {
    uint8_t *base; // host base of the region
    uintptr_t size; // bytes
    uint8_t *marks; // per page: nonzero = code page (write entries suppressed); one bit per owner (MEM_CODE_*)
    // Per page, the logical write slots that may map it (memory_write_alias_note):
    // MEM_ALIAS_SLOTS records of (MEM_WT_* tables << 20 | logical page), 0 =
    // empty; `alias_over` set when a page outgrew its slots (its mark scans
    // the tables instead).  Allocated on the first note.
    uint32_t *alias;
    uint8_t *alias_over;
} mem_code_region_t;
extern mem_code_region_t g_mem_code_regions[MEM_CODE_REGIONS_MAX];
extern int g_mem_code_region_count;

// Bumped by every memory_map_init: derived caches keyed by host pointers
// (the predecode pool) compare it and reset themselves.
extern uint32_t g_mem_map_generation;

// Per 256-page chunk of the logical address space: nonzero once any write
// SoA entry was ever planted in that chunk.  Lets memory_code_page_mark
// find the logical aliases of a host page by scanning only populated
// chunks instead of the whole (1M-entry) arrays.
extern uint8_t *g_mem_soa_chunk;

// Count of guest stores that hit a code page (took the slow path and
// invalidated), for predecode.stats.
extern uint64_t g_mem_code_write_count;

// Invalidation hook installed by the predecode pool: called with the host
// range a store or host-side writer is about to change.  NULL = no cache.
extern void (*g_mem_code_written_hook)(const uint8_t *host, uint32_t len);

// Resolve a host pointer to its code region and page; -1 if outside every
// region (device windows, card VRAM, declaration ROMs).
static inline int memory_code_region_of(const uint8_t *host, uint32_t *page_out) {
    for (int i = 0; i < g_mem_code_region_count; i++) {
        uintptr_t off = (uintptr_t)host - (uintptr_t)g_mem_code_regions[i].base;
        if (off < g_mem_code_regions[i].size) {
            *page_out = (uint32_t)(off >> MEM_PAGE_SHIFT);
            return i;
        }
    }
    return -1;
}

// True when the host page holding `host` is a marked code page.
static inline bool memory_host_is_code(const uint8_t *host) {
    uint32_t page;
    int r = memory_code_region_of(host, &page);
    return r >= 0 && g_mem_code_regions[r].marks[page] != 0;
}

// Which write table(s) a fill or a refusal concerns (memory_write_fill).
#define MEM_WT_SUPER 1u // g_supervisor_write
#define MEM_WT_USER  2u // g_user_write
#define MEM_WT_EXTRA 4u // g_mem_extra_write (a fill with no MEM_WT_* table)

// Record that write table(s) `tables` (MEM_WT_*; 0 = the extra table) may
// map logical page `page_index` onto the host page holding `host`, so the
// page's code mark finds the alias without scanning the tables.
void memory_write_alias_note(uint32_t page_index, const uint8_t *host, unsigned tables);

// The refused-write record: one bit per page and write table, set exactly
// where the switch core would hold a live write entry that the code-page
// marks took away (a fill they refused, an entry they zeroed), and cleared
// wherever the switch core would lose that entry (a TLB invalidation, a
// fill that leaves the page read-only).  The 68K MMU slow path consults it
// so a store into such a page completes as the cache hit it is on the
// switch core -- without the table walk, and so without the walk's U/M and
// MMUSR side effects.  Nothing sets a bit while predecode marks no page.
void memory_write_refused_set(uint32_t page_index, unsigned tables);
void memory_write_refused_clear(uint32_t page_index, unsigned tables);
void memory_write_refused_reset(void);
bool memory_write_refused(uint32_t page_index, bool supervisor);

// The one way to plant a WRITE SoA entry: records the chunk for the
// reverse scan and refuses the entry (returns 0) when the host page is a
// code page, noting the refusal for `tables` (the write tables the caller
// fills with the result: MEM_WT_*).  `host` is any pointer into the host
// page being mapped.
static inline uintptr_t memory_write_fill(uint32_t page_index, const uint8_t *host, uintptr_t adjusted,
                                          unsigned tables) {
    if (g_mem_soa_chunk)
        g_mem_soa_chunk[page_index >> 8] = 1;
    memory_write_alias_note(page_index, host, tables);
    if (__builtin_expect(memory_host_is_code(host), 0)) {
        memory_write_refused_set(page_index, tables);
        return 0;
    }
    return adjusted;
}

// Register a host buffer as a code region (unit tests; region 0 is the
// image and is registered by memory_map_init).  Returns the region index
// or -1 when the table is full.
int memory_code_region_register(uint8_t *base, uintptr_t size);

// Who holds a code-page mark: the predecode pool (a block decoded from the
// page) and the PowerPC translation tier (a translation of it).  A page is
// a code page while either holds it; each drops only its own.
#define MEM_CODE_PREDECODE 1u
#define MEM_CODE_JIT       2u

// Mark the host page as a code page for `owner`: sets the owner's bit and,
// on the page's first mark, zeroes every write SoA entry (supervisor and
// user) that currently maps to it.  Idempotent.
void memory_code_page_mark_owner(const uint8_t *host_page, uint8_t owner);
// Drop `owner`'s mark; the write entries refill lazily once no owner is left.
void memory_code_page_unmark_owner(const uint8_t *host_page, uint8_t owner);
// The predecode pool's marks (block decoded / evicted or demoted).
static inline void memory_code_page_mark(const uint8_t *host_page) {
    memory_code_page_mark_owner(host_page, MEM_CODE_PREDECODE);
}
static inline void memory_code_page_unmark(const uint8_t *host_page) {
    memory_code_page_unmark_owner(host_page, MEM_CODE_PREDECODE);
}

// A host-side writer (DMA, debug poke, ROM install, page-table R/C update)
// changed `len` bytes at `host`: invalidate any cached code covering them.
// Cheap when no page in the range is marked.
void memory_host_written(const uint8_t *host, uint32_t len);

// === Fast-table entry encoding ===
// Odd entry  = RAM/ROM: the adjusted host address (host - guest page) | 1.
// Even entry, non-zero = a device page: pointer to its mem_dev_desc_t, so the
//   slow path dispatches straight to the handler that decodes the page.
// Zero entry = slow path (unmapped, protected, logpointed, MMU TLB miss).
// The RAM test is one bit test, as the zero test was; the -1 folds into the
// load's address arithmetic.  Zero keeps meaning "slow path", so every writer
// that zeroes an entry to force the slow path works unchanged.
#define MEM_RAM_ENTRY(adjusted) memory_ram_entry((uintptr_t)(adjusted))
#define MEM_ENTRY_IS_RAM(e)     (((e) & (uintptr_t)1u) != 0)
#define MEM_ENTRY_IS_DEV(e)     ((e) != 0 && !MEM_ENTRY_IS_RAM(e))
#define MEM_ENTRY_HOST(e, addr) ((uint8_t *)((e) - (uintptr_t)1u + (uintptr_t)(addr)))

// Tag an adjusted host address as a RAM entry.  Host page buffers are page
// aligned, so the adjusted address is even; an odd one would read back as a
// device pointer once tagged.
static inline uintptr_t memory_ram_entry(uintptr_t adjusted) {
    GS_ASSERTF((adjusted & 1u) == 0, "RAM entry at an odd adjusted address %p", (void *)adjusted);
    return adjusted | (uintptr_t)1u;
}

// A device page resolved once (at fill time) to the handler that decodes it:
// device offset = sub_base + page offset (lane-reversed for a PCI window).
// Owned by the memory map (one per physical page, reused across flushes);
// 16-byte aligned so its address is even.
typedef struct mem_dev_desc {
    const memory_interface_t *iface;
    void *ctx;
    uint32_t sub_base;
    uint32_t ppage; // the physical page this descriptor resolves
    uint32_t gen; // the map's device generation it was resolved in
    uint8_t lane_reverse; // PCI window with byte-lane reversal (pci.h)
    uint8_t valid; // resolved to a handler (0: stays on the slow path)
} mem_dev_desc_t;

// Resolve physical page `ppage` to a descriptor, or NULL when the page cannot
// be dispatched directly (no device, partially claimed PCI page, ...).
const mem_dev_desc_t *memory_dev_desc_for_page(uint32_t ppage);
// Install a device entry for `page` in `table` (recorded for the flush).
void memory_dev_entry_install(uintptr_t *table, uint32_t page, const mem_dev_desc_t *d);
// Zero every installed device entry and re-resolve descriptors on next use
// (the PCI decode changed).
void memory_dev_entries_flush(void);
// Physical page `ppage` changed what backs it: drop entries resolved from it
// (memory_decode_changed does, for the pages it marks).
void memory_dev_page_changed(uint32_t ppage);
// Drop the install records for `table` without writing to it (the table is
// about to be freed).
void memory_dev_entries_forget(const uintptr_t *table);
// True while the selected map plants device entries in its physical
// (real-mode) view too (the PowerPC front end: memory_cpu_hooks_t).
extern bool g_mem_dev_entries_phys;

// === Inline Accessors (SoA fast-path with adjusted-base trick) ===
// Odd entry in g_active_read/write = adjusted host address | 1.
// Anything else = slow path (device page descriptor, unmapped, or TLB miss).
// Always inlined: the interpreter loops are large enough that the compiler
// otherwise outlines these, turning every guest load and store into a call.

static inline __attribute__((always_inline)) uint8_t memory_read_uint8(uint32_t addr) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base), 1))
        return LOAD_BE8(MEM_ENTRY_HOST(base, masked));
    return memory_read_uint8_slow(masked);
}

static inline __attribute__((always_inline)) uint16_t memory_read_uint16(uint32_t addr) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];
    // Fast path: non-zero entry and access doesn't cross page boundary
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 2, 1))
        return LOAD_BE16(MEM_ENTRY_HOST(base, masked));
    return memory_read_uint16_slow(masked);
}

static inline __attribute__((always_inline)) uint32_t memory_read_uint32(uint32_t addr) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];
    // Fast path: non-zero entry and access doesn't cross page boundary
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 4, 1)) {
        return LOAD_BE32(MEM_ENTRY_HOST(base, masked));
    }
    return memory_read_uint32_slow(masked);
}

// Instruction prefetch: the opcode word, plus the following word when it is
// free to take.
//
// The decoders fetch 32 bits at the PC so the opcode and its first extension
// word arrive together.  A plain memory_read_uint32 at the last word of a page
// reads FORWARD into the next page, which can fault or perform a phantom
// device read on a page the instruction never touches -- and real hardware
// does the opposite: MC68030UM 7.2 says the processor "always prefetches
// instructions by reading a long word from a long-word address (A1:A0 = 00),
// regardless of port size or alignment", i.e. it aligns DOWN and stays inside
// the page.  A fault on a prefetched word that is never used must also not be
// delivered (MC68030UM 8.2; MC68040UM: "the processor does not take the
// exception until it attempts to use the instruction").
//
// So: keep the 32-bit read whenever it is in-page -- byte-for-byte the fast
// path above, which is why this costs nothing in the decoder loop -- and when
// it is not, return just the opcode word in the high half.  Consumers of the
// low half (only the MOVES direction bit, cpu_decode.h) re-read it from the PC
// when they need it, by which point the access is deliberate rather than
// speculative.  Narrowing the fast path itself to a 16-bit read instead was
// measured at +6.7% on the SE/30 row: the ldrh/rev16 pair is a wash in the
// loop header, but losing the 32-bit load perturbs register allocation across
// the whole decoder body.
static inline uint32_t memory_read_prefetch32(uint32_t addr) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 4, 1)) {
        return LOAD_BE32(MEM_ENTRY_HOST(base, masked));
    }
    // Out of page (or no SoA entry): take the opcode word only.
    return (uint32_t)memory_read_uint16_slow(masked) << 16;
}

static inline __attribute__((always_inline)) void memory_write_uint8(uint32_t addr, uint8_t value) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_write[masked >> MEM_PAGE_SHIFT];
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base), 1)) {
        STORE_BE8(MEM_ENTRY_HOST(base, masked), value);
        return;
    }
    memory_write_uint8_slow(masked, value);
}

static inline __attribute__((always_inline)) void memory_write_uint16(uint32_t addr, uint16_t value) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_write[masked >> MEM_PAGE_SHIFT];
    // Fast path: non-zero entry and access doesn't cross page boundary
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 2, 1)) {
        STORE_BE16(MEM_ENTRY_HOST(base, masked), value);
        return;
    }
    memory_write_uint16_slow(masked, value);
}

static inline __attribute__((always_inline)) void memory_write_uint32(uint32_t addr, uint32_t value) {
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_write[masked >> MEM_PAGE_SHIFT];
    // Fast path: non-zero entry and access doesn't cross page boundary
    if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 4, 1)) {
        STORE_BE32(MEM_ENTRY_HOST(base, masked), value);
        return;
    }
    memory_write_uint32_slow(masked, value);
}

#endif // MEMORY_H
