// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// memory.c
// Memory map management and RAM/ROM access for Granny Smith.

// ============================================================================
// Includes
// ============================================================================

#include "memory.h"
#include "lisa_mmu.h"
#include "memory_class.h"
#include "mmu.h"
#include "out.h"

#include "addr_format.h"
#include "checkpoint.h"
#include "common.h"
#include "cpu.h"
#include "debug.h"
#include "gs_assert.h"
#include "log.h"
#include "object.h"
#include "platform.h"
#include "rom.h"

// The category memory logpoints already use (AGENTS.md); log.set memory N.
LOG_USE_CATEGORY_NAME("memory");

// === Bus-error window ======================================================
//
// The window is a field of the memory map (bus_err), passed to memory_map_init
// by the board.  The slow path that consults it runs on the fast-path aliases
// and holds no memory_map_t, so the selected map's window is aliased here,
// with the other aliases, by memory_map_select.
// The test lives in memory.c rather than in each MMU because it is a property
// of the BUS: it applies with the MMU off (most of POST) as well as on the
// MMUs' transparent-translation paths.
static uint32_t g_bus_err_lo = 1; // lo > hi: an empty window while no map is installed
static uint32_t g_bus_err_hi = 0;

// True when an unanswered access at `addr` should fault rather than float.
bool memory_addr_faults_when_unmapped(uint32_t addr) {
    return addr >= g_bus_err_lo && addr <= g_bus_err_hi;
}

#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// Page table globals (defined here, declared extern in memory.h).
//
// One map is active at a time, by design: the fast path reads these globals
// rather than taking a memory_map_t*, because threading a context pointer
// through every guest memory access would cost the hot path for a use (two
// maps live at once) nothing needs.  Each map owns its arrays; these alias
// the selected one (memory_map_select), so building or inspecting a second
// machine means selecting its map, not sharing state.
static page_entry_t *g_page_table = NULL; // read outside this file through memory_phys_page
// The selected map's unresolved summary (memory_map_t.unres_chunk); NULL for
// a map without claims.
static uint8_t *g_unres_chunk = NULL;
#define UNRES_CHUNK_SHIFT 8

static void resolve_page(uint32_t page);

// The entry for physical page `page` (in range), resolved from the claims
// when its decode changed: the one way this file reads the page table.  The
// common case is one byte load.
static inline page_entry_t *pt(uint32_t page) {
    if (__builtin_expect(g_unres_chunk != NULL && g_unres_chunk[page >> UNRES_CHUNK_SHIFT] != 0, 0))
        resolve_page(page);
    return &g_page_table[page];
}
uint32_t g_address_mask = 0; // set by memory_map_init; 0 here means "pre-init, do not use"
uint32_t g_page_count = 0; // number of pages in current page table

// SoA fast-path arrays (RAM: adjusted base | 1; device page: its descriptor; zero = slow path)
uintptr_t *g_supervisor_read = NULL;
uintptr_t *g_supervisor_write = NULL;
uintptr_t *g_user_read = NULL;
uintptr_t *g_user_write = NULL;
uintptr_t *g_mem_extra_write = NULL;

// Active pointers (switched per sprint based on SR.S bit)
uintptr_t *g_active_read = NULL;
uintptr_t *g_active_write = NULL;

// Deferred bus error signal: set by slow paths on unmapped MMU accesses.
// Zeroing *g_bus_error_instr_ptr forces the decoder loop to exit early.
bool g_bus_error_pending = false;
uint32_t g_bus_error_address = 0;
bool g_bus_error_rw = false;
// FC (SSW[2:0]) of the faulting access, set with g_bus_error_pending; see
// docs/internals/core/memory/memory.md ("The faulting function code").
uint32_t g_bus_error_fc = 5;
// 1 if the fault came from a PMMU descriptor failure (invalid/perm/write-
// protect) and the handler is expected to fix-up the PTE and retry; 0 if the
// fault was a plain bus timeout (unmapped physical in a NuBus slot range)
// where the handler expects skip-instruction semantics (e.g. Mac ROM RAM
// and slot probes).  Selects Format $B vs Format $A dispatch.
bool g_bus_error_is_pmmu = false;
// The 68000 core raises its address errors through the same deferred path
// (cpu_68000.c): this distinguishes them from a bus error at delivery.
bool g_bus_error_is_address = false;
uint32_t g_m68k_fault_regs[16]; // the 68000 register file at the address error (cpu_internal.h)
uint8_t g_m68k_fault_ccr;
uint32_t *g_bus_fault_regfile = NULL; // see memory.h
uint32_t g_bus_fault_regs[16];
bool g_bus_fault_regs_valid = false;
unsigned g_bus_fault_size = 0;

// Copy the running 68K's register file as it stands at a latched MMU fault,
// with the faulting access's width.
static inline void bus_fault_snapshot_regs(unsigned size) {
    if (g_bus_fault_regfile) {
        memcpy(g_bus_fault_regs, g_bus_fault_regfile, sizeof g_bus_fault_regs);
        g_bus_fault_size = size;
        g_bus_fault_regs_valid = true;
    }
}
uint32_t *g_bus_error_instr_ptr = NULL;
// Physical page-fill hook of the PowerPC families: memory_map_host_region()
// fills card-registered host regions through it at once.  NULL on 68k
// machines, whose boards project the map's region list themselves
// (memory_map_host_regions_fill).
void (*g_mem_host_fill)(uint32_t page_index, uint8_t *host_ptr, bool writable) = NULL;

// The running sprint's state shared with the slow paths (memory.h).  The
// scheduler sets it up at each sprint's start and harvests it at its end;
// it is stored here so every build that links the memory slow paths has it.
sprint_io_t g_sprint_io;

// Memory logpoint support: non-zero entries force the page through the slow
// path even when the underlying page is plain RAM/ROM.  See memory.h.
// Per-page logpoint refcounts.  uint16_t, not uint8_t: the install side
// saturated at 255 while the uninstall side decremented unconditionally, so
// the counter stopped being a refcount the moment it saturated.  With 300
// logpoints on one page, installs 256..300 did not increment, removing 255 of
// them drove the count to 0, rebuild_soa_page() restored the direct mapping,
// and the 45 SURVIVING logpoints on that page silently stopped firing.
//
// An extreme configuration, but a silent wrong answer in a debugger is the
// worst failure mode a debugging tool has -- it makes you conclude the guest
// never touched the address.  One extra byte per 4 KB of address space.
uint16_t *g_mem_logpoint_page_count = NULL;
uint16_t *g_mem_logpoint_phys_page_count = NULL;
// Alias of the installed map's armed-logpoint count (memory_map_t's
// logpoints_active, install calls minus uninstall calls).  Zero lets every
// slow-path access skip logpoint_lookup with one load — the arrays above are
// always allocated, so their NULL checks never short-circuit.  Set from the
// map at memory_map_init and cleared with it, like the arrays it summarises.
static uint32_t g_mem_logpoints_active = 0;
// The map whose state the aliases above currently mirror (NULL: none).
static memory_map_t *g_installed_map = NULL;
memory_logpoint_hook_t g_mem_logpoint_hook = NULL;
bool g_user_soa_reserved = false;
void (*g_mem_map_changed)(void) = NULL;
uint32_t (*g_mem_logical_xlate)(void *ctx, uint32_t addr, bool *ok) = NULL;
void *g_mem_logical_xlate_ctx = NULL;

// Slow-path access counter (diagnostic; exposed as memory.slowpath_count)
uint64_t g_mem_slowpath_count = 0;
uint32_t g_uncached_read_cycles = 0;
mem_lines_t *g_mem_lines = NULL;
// 1 MB-granularity histogram of slow-path addresses (24-bit space = 16 buckets)
// Slow-path histogram bucket.  The old single `(addr >> 20) & 0xF` indexed
// address bits 20-23 only, so buckets aliased every 16 MB and $50F00000 (an
// SE/30 I/O window) shared a bucket with $FFF00000 (a ROM mirror) -- the
// histogram could not tell them apart, which is most of what you want it for.
// Split instead: the low 16 MB, where a 24-bit machine spends all its time,
// keeps bits 20-23 so the VIA, IWM and ROM-overlay windows stay separate;
// everything above is bucketed by bits 28-31 in the upper half of the table.
#define MEM_SLOWPATH_BUCKET(a) (((a) < 0x01000000u) ? (((a) >> 20) & 0xFu) : (0x10u | (((a) >> 28) & 0xFu)))
uint64_t g_mem_slowpath_hist[32] = {0};

// Code-page coherence state (memory.h "Code-page coherence"): the region
// table, the per-chunk occupancy flags for the reverse scan, the write
// counter and the predecode invalidation hook.
mem_code_region_t g_mem_code_regions[MEM_CODE_REGIONS_MAX];
int g_mem_code_region_count = 0;
uint32_t g_mem_map_generation = 0;
uint8_t *g_mem_soa_chunk = NULL;
uint64_t g_mem_code_write_count = 0;
void (*g_mem_code_written_hook)(const uint8_t *host, uint32_t len) = NULL;

// A guest store is about to land on host bytes: if they belong to a code
// page, count it and let the predecode cache drop the covered entries.
static inline void code_write_notify(const uint8_t *host, uint32_t len) {
    if (__builtin_expect(memory_host_is_code(host), 0)) {
        g_mem_code_write_count++;
        if (g_mem_code_written_hook)
            g_mem_code_written_hook(host, len);
    }
}

// ============================================================================
// Type Definitions
// ============================================================================

typedef struct mapping {
    struct mapping *next;
    char *name;
    void *device;
    uint32_t addr;
    uint32_t size;
    memory_interface_t memory_interface;
} mapping_t;

// The host regions on the bus map (card VRAM, declaration ROMs, and aliases
// of them), as memory_map_host_region and its alias registered them.  On the
// PowerPC families the page-fill hook has filled each already, and the list
// is what the alias call looks a window up in; on a 68k machine the board
// projects the list into the page table (memory_map_host_regions_fill).
#define MEM_HOST_FILL_MAX 16
typedef struct mem_host_fill_region {
    uint8_t *host;
    uint32_t phys_base;
    uint32_t size;
    bool writable;
    bool alias; // a second window of another region: never shadows a device page
} mem_host_fill_region_t;

// One installed device entry (memory.h, mem_dev_desc_t): the table and slot.
typedef struct mem_dev_install {
    uintptr_t *table;
    uint32_t page;
} mem_dev_install_t;

typedef struct memory {

    mapping_t *map;

    uint8_t *image; // flat RAM+ROM buffer

    // The page table and fast-path arrays this map owns; the g_* fast-path
    // globals alias them while the map is selected (memory_map_select).
    page_entry_t *page_table;
    int page_count;
    uint32_t address_mask; // the address space the page table spans (fixed)
    // The CPU's address decode, aliased by g_address_mask while selected:
    // address_mask unless the board narrowed it (memory_map_set_cpu_decode).
    uint32_t cpu_address_mask;
    uintptr_t *supervisor_read, *supervisor_write, *user_read, *user_write;
    uint16_t *logpoint_page_count, *logpoint_phys_page_count;
    uint8_t *soa_chunk; // write-entry occupancy per 256-page chunk (g_mem_soa_chunk)
    // The refused-write record (memory.h): MEM_WT_* bits per page, allocated
    // on the first refusal; the pages set since the last reset, for a cheap
    // clear (overflow: clear the whole array).
    uint8_t *write_refused;
    uint32_t *refused_pages;
    uint32_t refused_count;
    bool refused_overflow;
    // SoA population tracker: the page indices written into the SoA arrays
    // since the last invalidation, so memory_soa_invalidate zeroes those
    // rather than the whole arrays.  A list that outgrows its capacity
    // (TLB_TRACK_LIMIT) sets track_overflow, and the next invalidation
    // zeroes everything instead.
    uint32_t *track_page;
    uint32_t track_count, track_cap;
    bool track_overflow;

    // What the machine hangs on its map (aliased while selected).
    memory_cpu_hooks_t cpu_hooks;
    void (*host_fill)(uint32_t page_index, uint8_t *host_ptr, bool writable);
    struct mmu_state *pmmu;
    struct lisa_mmu *lisa_mmu;
    // Host windows on the bus map (memory_map_host_region)
    mem_host_fill_region_t host_fill_regions[MEM_HOST_FILL_MAX];
    int host_fill_count;

    // The board's bus-error window (aliased by g_bus_err_lo/hi while installed)
    memory_bus_err_window_t bus_err;

    // Armed memory logpoints on this map (aliased by g_mem_logpoints_active)
    uint32_t logpoints_active;

    // Machine-parameterised sizes (set by memory_map_init)
    uint32_t ram_size; // RAM region size in bytes
    uint32_t rom_size; // ROM content size in bytes

    // Path of the ROM file the map was built with (or the one a checkpoint
    // names), reported as rom.path and written back into checkpoints; NULL
    // when the ROM came from bytes with no file behind them.  The ROM's
    // identity is computed from the bytes on demand (rom.c), not stored.
    char *rom_filename;

    // Device pages in the fast tables: the resolver of the bus windows on the
    // map (pci.c), one descriptor per physical page (allocated on first
    // resolve), the generation a flush bumps, and every installed entry.
    memory_dev_resolver_t dev_resolve;
    mem_dev_desc_t **dev_desc;
    uint32_t dev_gen;
    mem_dev_install_t *dev_inst;
    uint32_t dev_inst_n, dev_inst_cap;

    // The decode claims (memory_claim), and the unresolved summary: one byte
    // per 256 pages, 0 when none of the chunk's entries is unresolved, 1 when
    // some may be, 2 when the whole chunk is and its entries are not marked
    // yet (so marking 2 GB is 2,048 byte writes).
    decode_claim_t *claims;
    int n_claims, cap_claims;
    uint8_t *unres_chunk;
    struct host_window *host_windows; // memory_claim_host's owners

    // Object-tree binding — lifetime tied to memory_map_init / delete.
    struct object *memory_object;
    struct object *peek_object;
    struct object *poke_object;

} memory_map_t;

// The address space the selected map's page table spans, for the paths that
// register regions in it: the board may have narrowed the CPU's decode
// (g_address_mask) since, but a region's pages are where its address is.
static inline uint32_t map_space_mask(void) {
    return g_installed_map ? g_installed_map->address_mask : g_address_mask;
}

// ============================================================================
// Page Table Slow Paths
// ============================================================================
// The slow path is entered when the SoA fast-path entry is zero.
// Addresses arriving here are already masked by g_address_mask.
// Dispatch order: device I/O (via page_entry_t) → MMU TLB handling via
// mmu_handle_fault(...) and deferred bus error signaling → unmapped (return $FF).

// Forward declaration: lazy-install identity SoA for a host-backed page when
// the MMU is disabled.  Defined further down in this file.
static void rebuild_soa_page(uint32_t p);

// Whether a store to physical `phys` may go to the host byte it reads
static bool memory_phys_writable(uint32_t phys) {
    bool writable;
    return memory_phys_host(phys, &writable) && writable;
}

// Returns true iff the page can take a direct identity host mapping under
// the current state (MMU disabled, host-backed, not a device, no logpoint).
// Used by the slow paths to decide whether to lazy-install the SoA entry.
static inline bool can_lazy_install(uint32_t page, const page_entry_t *pe) {
    if (g_mmu && g_mmu->enabled)
        return false;
    if (!pe->host_rd || pe->dev)
        return false;
    if (g_mem_logpoint_page_count && g_mem_logpoint_page_count[page])
        return false;
    return true;
}

// Does the access at `addr` hit a memory logpoint (logical or physical-space)?
// Sets *host_out to the host pointer for the access (MMU-translated when the
// MMU is enabled), and *writable_out to whether the host page is writable.
// Returns false if no logpoint covers this page.
//
// Split in two so the nothing-armed answer costs one inlined load at the
// call site: every I/O slow-path access asks this question, and with zero
// logpoints armed even the call/return overhead was measurable (~3% of a
// PDM boot under callgrind).
static bool logpoint_lookup_armed(uint32_t addr, bool write, uint8_t **host_out, bool *writable_out) {
    uint32_t page = addr >> MEM_PAGE_SHIFT;
    bool logical_watched = g_mem_logpoint_page_count && g_mem_logpoint_page_count[page];
    bool phys_watched = false;
    uint32_t phys_addr = addr;

    if (g_mmu && g_mmu->enabled) {
        bool supervisor = (g_active_write == g_supervisor_write);
        phys_addr = mmu_translate_debug(g_mmu, addr, supervisor);
    } else if (logical_watched && g_mem_logical_xlate) {
        // A logically-watched page reaches here with its LOGICAL address
        // (ppc_dxlate_slow keeps the EA for watched pages); resolve the
        // physical backing through the CPU's current data context.
        bool ok;
        uint32_t pa = g_mem_logical_xlate(g_mem_logical_xlate_ctx, addr, &ok);
        if (ok)
            phys_addr = pa;
    }
    // The physical watch applies whichever regime produced phys_addr —
    // MMU-translated, PPC-translated, or the address itself (which IS
    // physical when a PPC slow translation already rewrote it, and equals
    // logical on MMU-less machines).
    if (g_mem_logpoint_phys_page_count && (phys_addr >> MEM_PAGE_SHIFT) < (uint32_t)g_page_count &&
        g_mem_logpoint_phys_page_count[phys_addr >> MEM_PAGE_SHIFT])
        phys_watched = true;

    if (!logical_watched && !phys_watched)
        return false;

    if (g_mmu && g_mmu->enabled) {
        // Route through the real physical address so writes land in the page
        // the guest actually sees, not the g_page_table identity alias.
        uint8_t *base = memory_phys_host(phys_addr & ~(uint32_t)MEM_PAGE_MASK, NULL);
        *host_out = base ? base + (phys_addr & MEM_PAGE_MASK) : NULL;
        *writable_out = base ? memory_phys_writable(phys_addr) : false;
    } else if ((phys_addr >> MEM_PAGE_SHIFT) < (uint32_t)g_page_count) {
        // No 68K MMU: phys_addr is the identity address or the PPC
        // translation from above — dispatch on ITS page entry.
        // The side the access takes: a split page reads one host page and
        // writes another.
        page_entry_t *pe = pt(phys_addr >> MEM_PAGE_SHIFT);
        uint8_t *side = write ? pe->host_wr : pe->host_rd;
        *host_out = side ? side + (phys_addr & MEM_PAGE_MASK) : NULL;
        *writable_out = pe->host_wr != NULL;
    } else {
        *host_out = NULL;
        *writable_out = false;
    }
    return true;
}

// The nothing-armed fast half: inlined into every slow-path caller.
static inline bool logpoint_lookup(uint32_t addr, bool write, uint8_t **host_out, bool *writable_out) {
    if (__builtin_expect(g_mem_logpoints_active == 0, 1))
        return false;
    return logpoint_lookup_armed(addr, write, host_out, writable_out);
}

// Notify the hook for an access that a DEVICE answered.  The RAM/ROM route
// above reads through a host pointer, which a device page does not have, so
// without this a logpoint on an I/O register never fires — and reports zero
// events, which reads exactly like "the guest never touches this register".
// Device pages never sit in the SoA fast path, so the notify costs the
// nothing-armed load and nothing more.
static inline void logpoint_notify_device(uint32_t addr, unsigned size, uint32_t value, bool is_write) {
    uint8_t *host;
    bool writable;
    if (g_mem_logpoint_hook && logpoint_lookup(addr, is_write, &host, &writable))
        g_mem_logpoint_hook(addr, size, value, is_write);
}

// Device dispatch + logpoint notify, one wrapper per access width.  `addr` is
// the access address the logpoint matches against (logical or physical, as
// the caller resolved it); `off` is the device-relative offset it dispatches.
// A device that does not implement one access width is decoded a byte at a
// time, which is what a real bus does for a peripheral that only claims the
// byte lanes.  These dispatches used to call the width handler unconditionally:
// a device page whose write_uint16 is NULL then jumped to address 0 and took
// the HOST down, reachable from ordinary guest state -- a crashed 68000 guest
// pushing an exception frame with a garbage A7 lands on exactly such a page.
// Composing is both the safe answer and the hardware-shaped one.  Slow path
// only; the fast path never reaches a device page.
static inline uint8_t dev_raw8(const page_entry_t *pe, uint32_t off) {
    return pe->dev->read_uint8 ? pe->dev->read_uint8(pe->dev_context, off) : 0xFF;
}
static inline void dev_raw_w8(const page_entry_t *pe, uint32_t off, uint8_t v) {
    if (pe->dev->write_uint8)
        pe->dev->write_uint8(pe->dev_context, off, v);
}

static inline uint8_t dev_read8(const page_entry_t *pe, uint32_t addr, uint32_t off) {
    uint8_t v = dev_raw8(pe, off);
    logpoint_notify_device(addr, 1, v, false);
    return v;
}
// A wide access at an address that is not a multiple of its width is several
// bus cycles on the real machine -- the 68030/68040 split it by byte lane, the
// byte at the lowest address landing in the most significant byte -- and a
// device sees each of them at its own address.  Handing the device one wide
// access at the odd address instead made it answer for the aligned register
// pair: MacTest Pro's Expansion Card test reads the 24AC's sense register with
// a longword move at $D8000D, and Mac OS 8.1 on a Power Macintosh polls the
// 8*24's Stopwatch status with a longword read at +$C3 (both hung or misread).
// The split goes to byte reads, which every device composes consistently.
static inline uint16_t dev_read16_raw(const page_entry_t *pe, uint32_t off) {
    if ((off & 1u) == 0 && pe->dev->read_uint16)
        return pe->dev->read_uint16(pe->dev_context, off);
    return (uint16_t)((dev_raw8(pe, off) << 8) | dev_raw8(pe, off + 1));
}
static inline uint32_t dev_read32_raw(const page_entry_t *pe, uint32_t off) {
    if (__builtin_expect((off & 3u) != 0, 0))
        return ((uint32_t)dev_raw8(pe, off) << 24) | ((uint32_t)dev_raw8(pe, off + 1) << 16) |
               ((uint32_t)dev_raw8(pe, off + 2) << 8) | dev_raw8(pe, off + 3);
    if (pe->dev->read_uint32)
        return pe->dev->read_uint32(pe->dev_context, off);
    if (pe->dev->read_uint16)
        return ((uint32_t)pe->dev->read_uint16(pe->dev_context, off) << 16) |
               pe->dev->read_uint16(pe->dev_context, off + 2);
    return ((uint32_t)dev_raw8(pe, off) << 24) | ((uint32_t)dev_raw8(pe, off + 1) << 16) |
           ((uint32_t)dev_raw8(pe, off + 2) << 8) | dev_raw8(pe, off + 3);
}
static inline uint16_t dev_read16(const page_entry_t *pe, uint32_t addr, uint32_t off) {
    uint16_t v = dev_read16_raw(pe, off);
    logpoint_notify_device(addr, 2, v, false);
    return v;
}
static inline uint32_t dev_read32(const page_entry_t *pe, uint32_t addr, uint32_t off) {
    uint32_t v = dev_read32_raw(pe, off);
    logpoint_notify_device(addr, 4, v, false);
    return v;
}
static inline void dev_write8(const page_entry_t *pe, uint32_t addr, uint32_t off, uint8_t value) {
    dev_raw_w8(pe, off, value);
    logpoint_notify_device(addr, 1, value, true);
}
static inline void dev_write16_raw(const page_entry_t *pe, uint32_t off, uint16_t value) {
    if ((off & 1u) == 0 && pe->dev->write_uint16) {
        pe->dev->write_uint16(pe->dev_context, off, value);
        return;
    }
    dev_raw_w8(pe, off, (uint8_t)(value >> 8));
    dev_raw_w8(pe, off + 1, (uint8_t)value);
}
static inline void dev_write32_raw(const page_entry_t *pe, uint32_t off, uint32_t value) {
    if (__builtin_expect((off & 3u) != 0, 0)) { // split by byte lane (see dev_read16_raw)
        dev_raw_w8(pe, off, (uint8_t)(value >> 24));
        dev_raw_w8(pe, off + 1, (uint8_t)(value >> 16));
        dev_raw_w8(pe, off + 2, (uint8_t)(value >> 8));
        dev_raw_w8(pe, off + 3, (uint8_t)value);
        return;
    }
    if (pe->dev->write_uint32) {
        pe->dev->write_uint32(pe->dev_context, off, value);
        return;
    }
    if (pe->dev->write_uint16) {
        pe->dev->write_uint16(pe->dev_context, off, (uint16_t)(value >> 16));
        pe->dev->write_uint16(pe->dev_context, off + 2, (uint16_t)value);
        return;
    }
    dev_raw_w8(pe, off, (uint8_t)(value >> 24));
    dev_raw_w8(pe, off + 1, (uint8_t)(value >> 16));
    dev_raw_w8(pe, off + 2, (uint8_t)(value >> 8));
    dev_raw_w8(pe, off + 3, (uint8_t)value);
}
static inline void dev_write16(const page_entry_t *pe, uint32_t addr, uint32_t off, uint16_t value) {
    dev_write16_raw(pe, off, value);
    logpoint_notify_device(addr, 2, value, true);
}
static inline void dev_write32(const page_entry_t *pe, uint32_t addr, uint32_t off, uint32_t value) {
    dev_write32_raw(pe, off, value);
    logpoint_notify_device(addr, 4, value, true);
}

// ---- Held lines (memory.h, mem_lines_t) -----------------------------------

static void line_release(mem_line_t *l, bool write);

// The held line a device access of `size` at physical `phys` falls in, with
// its offset in *off; NULL when it is in none.  An access that straddles a
// line's edge flushes that line first, then goes to the device as usual.
static mem_line_t *line_find(uint32_t phys, unsigned size, uint32_t *off) {
    mem_lines_t *set = g_mem_lines;
    for (uint32_t i = 0; i < MEM_LINES; i++) {
        mem_line_t *l = &set->line[i];
        if (!l->held)
            continue;
        uint32_t o = phys - l->phys;
        if (o < MEM_LINE_SIZE && o + size <= MEM_LINE_SIZE) {
            l->used = ++set->clock;
            *off = o;
            return l;
        }
        if (phys + size > l->phys && phys < l->phys + MEM_LINE_SIZE) {
            line_release(l, true);
            if (!g_mem_lines)
                return NULL;
        }
    }
    return NULL;
}

// A device read served by a held line: true with *v filled.
static inline bool line_read(uint32_t phys, unsigned size, uint32_t *v) {
    uint32_t off;
    mem_line_t *l = line_find(phys, size, &off);
    if (!l)
        return false;
    const uint8_t *b = l->bytes + off;
    *v = size == 1 ? LOAD_BE8(b) : size == 2 ? LOAD_BE16(b) : LOAD_BE32(b);
    return true;
}

// A device store taken by a held line: true when it landed there.
static inline bool line_write_store(uint32_t phys, unsigned size, uint32_t value) {
    uint32_t off;
    mem_line_t *l = line_find(phys, size, &off);
    if (!l)
        return false;
    uint8_t *b = l->bytes + off;
    if (size == 1)
        STORE_BE8(b, value);
    else if (size == 2)
        STORE_BE16(b, value);
    else
        STORE_BE32(b, value);
    l->dirty = 1;
    l->aged = 0;
    return true;
}

// Decide whether a device registered at this logical page should be
// dispatched directly, or whether the access must instead fall through to the
// MMU table walk.
//
// The motivating case is the 24-bit Memory Manager: a master pointer's high
// byte carries lock/purge/resource flags, so a relocatable block at physical
// $00xxxxxx is dereferenced as logical $40xxxxxx.  The 24-bit MMU tree
// (TC.IS=8) strips the flag byte back to $00xxxxxx (real RAM), but the static
// page-table device mapping for the $40xxxxxx ROM/I-O window would otherwise
// shadow that translation and return ROM garbage — corrupting the heap and
// hanging the OS (observed booting the IIfx 8bpp under memory pressure, where
// the Font Manager's purgeable strikes acquire the $40 purge flag).
//
// We must NOT, however, divert legitimate device I/O: in 24-bit mode the MMU
// remaps essentially every access non-identically, so a plain "is it
// identity?" test would strand the VIA/SCC/IOP registers.  Diversion is
// therefore limited to the case that actually matters: the MMU points the
// page at real host-backed RAM.  Anything still resolving to device or
// unmapped space keeps its direct dispatch, leaving 24-bit I/O untouched.
static inline bool dispatch_device_at_logical(uint32_t addr, bool supervisor) {
    if (!(g_mmu && g_mmu->enabled))
        return true; // MMU off: logical == physical
    uint32_t phys;
    // A FAILED walk (invalid PTE) must fault, never dispatch to a device — even
    // when a device is registered at this logical page.  This is not academic:
    // a user virtual address can legitimately land in a host-machine device
    // window (e.g. A/UX maps a process's image at virtual $47F00000, which sits
    // inside the IIfx ROM device window $40000000-$4FFFFFFF).  When such a page
    // is still demand-zero, copyout's touch must fault so the kernel pages it
    // in — dispatching the write to the ROM device instead silently drops it,
    // the page is never allocated, and the subsequent copy lands on physical 0
    // (the vector table).  mmu_translate_debug can't catch this on its own: a
    // failed walk returns phys==logical, indistinguishable from a true identity
    // map, so use the validity-reporting walk here.
    if (!mmu_translate_checked(g_mmu, addr, supervisor, &phys))
        return false; // translation failed → fall through to the MMU fault path
    if ((phys & ~(uint32_t)MEM_PAGE_MASK) == (addr & ~(uint32_t)MEM_PAGE_MASK))
        return true; // identity mapping — dispatch as usual
    // Non-identity: only divert to the table walk when the target is real RAM.
    return memory_phys_host(phys & ~(uint32_t)MEM_PAGE_MASK, NULL) == NULL;
}

// Latch a deferred bus error on behalf of a DEVICE that terminates an
// access with a transfer error — the PDM's BART windows, where an empty
// slot answers the Slot Manager's declaration-ROM probe with a recoverable
// fault rather than data.  Same delivery as the unmapped-page faults the
// slow paths raise below: the CPU seam takes it at the sprint boundary (68k
// bus error / 601 machine check).  Signalling one from a read is a read
// side effect, so such a device implements peek_* (memory_interface_t) and
// an inspection never reaches here through it.
void memory_signal_bus_error(uint32_t addr, bool write) {
    if (g_bus_error_pending)
        return;
    g_bus_error_pending = true;
    g_bus_error_address = addr;
    g_bus_error_rw = !write; // the flag reads "true = read"
    g_bus_error_fc = (g_active_read == g_supervisor_read) ? 5 : 1;
    g_bus_error_is_pmmu = false; // a plain bus timeout, not a descriptor fix-up
    memory_end_sprint(g_bus_error_instr_ptr); // force the decoder loop to exit
}

// Slow path for 8-bit reads: device I/O, MMU TLB miss, or unmapped
// One body for memory_read_uint{8,16,32}_slow.
//
// `size` is a compile-time constant at every call site, so every `size ==`
// test and the whole in-page guard fold away: the three generated functions
// come out within a few instructions of the hand-written ones they replace,
// with no new out-of-line call.  The FAST path is unaffected either way --
// it never CALLS these, it falls out to them through a tail branch.
//
// These six slow paths carried ~60-75% duplicated logic, which is why a fix
// here historically had to be made six times over.
static inline __attribute__((always_inline)) uint32_t load_be_n(const uint8_t *p, unsigned size) {
    return size == 1 ? LOAD_BE8(p) : size == 2 ? LOAD_BE16(p) : LOAD_BE32(p);
}
// Only a PowerPC holds a line, and its device accesses reach here with the
// physical address (its translation runs first; there is no 68K MMU).
static inline __attribute__((always_inline)) uint32_t dev_read_n(const page_entry_t *pe, uint32_t addr, uint32_t off,
                                                                 unsigned size) {
    uint32_t lv;
    if (__builtin_expect(g_mem_lines != NULL, 0) && line_read(addr, size, &lv)) {
        logpoint_notify_device(addr, size, lv, false);
        return lv;
    }
    return size == 1 ? dev_read8(pe, addr, off) : size == 2 ? dev_read16(pe, addr, off) : dev_read32(pe, addr, off);
}

#ifdef PD_PROFILE
// Slow-path accesses made while an executor runs from a predecoded block
// (the page-heat profiler, predecode.c): each would leave a translation.
extern uint64_t g_pd_prof_slow_in_block;
extern struct pd_block *g_pd_current;
#define PD_PROF_SLOW()                                                                                                 \
    do {                                                                                                               \
        if (g_pd_current)                                                                                              \
            g_pd_prof_slow_in_block++;                                                                                 \
    } while (0)
#else
#define PD_PROF_SLOW() ((void)0)
#endif

// ---- Device pages in the fast tables (memory.h, mem_dev_desc_t) -----------
// A device page's fast-table entry points at a descriptor naming the handler
// that decodes it, resolved once here instead of per access (for a PCI
// window, through the bus's decode).  Installed by the PowerPC MMU fills
// (logical tables) and, on PowerPC machines, by the slow path for the
// real-mode view.  The selected map owns the descriptors and the record of
// every installed entry, so a flush is O(installed entries).

bool g_mem_dev_entries_phys;

// Descriptor allocation: 16-byte aligned so the pointer is even.
#define DEV_DESC_ALLOC (((sizeof(mem_dev_desc_t)) + 15u) & ~(size_t)15u)

// The descriptor for `ppage` resolved afresh into `d`; false when the page
// stays on the per-access path.
static bool dev_desc_resolve(memory_map_t *m, uint32_t ppage, mem_dev_desc_t *d) {
    const page_entry_t *pe = pt(ppage);
    if (!pe->dev)
        return false;
    uint32_t off = (ppage << MEM_PAGE_SHIFT) - pe->base_addr;
    if (m->dev_resolve && m->dev_resolve(pe->dev, pe->dev_context, ~0u, NULL)) {
        // A bus window: resolved only when one handler decodes the whole page.
        if (!m->dev_resolve(pe->dev, pe->dev_context, off, d))
            return false;
    } else {
        d->iface = pe->dev;
        d->ctx = pe->dev_context;
        d->sub_base = off;
        d->lane_reverse = 0;
    }
    return true;
}

const mem_dev_desc_t *memory_dev_desc_for_page(uint32_t ppage) {
    memory_map_t *m = g_installed_map;
    if (!m || ppage >= g_page_count || !g_page_table || !pt(ppage)->dev)
        return NULL;
    if (!m->dev_desc) {
        m->dev_desc = calloc(m->page_count, sizeof *m->dev_desc);
        if (!m->dev_desc)
            return NULL;
    }
    mem_dev_desc_t *d = m->dev_desc[ppage];
    if (d && d->gen == m->dev_gen)
        return d->valid ? d : NULL; // resolved in this generation (either way)
    if (!d) {
        d = aligned_alloc(16, DEV_DESC_ALLOC);
        if (!d)
            return NULL;
        m->dev_desc[ppage] = d;
    }
    // No table holds `d` now: a stale generation's entries were zeroed by the
    // flush or memory_dev_page_changed, so it can be rewritten in place.
    mem_dev_desc_t fresh = {0};
    fresh.valid = dev_desc_resolve(m, ppage, &fresh) ? 1 : 0;
    fresh.ppage = ppage;
    fresh.gen = m->dev_gen;
    *d = fresh;
    return d->valid ? d : NULL;
}

// Drop install records whose slot no longer holds a device entry, and
// duplicates (a slot zeroed and refilled is recorded twice).
static int dev_inst_cmp(const void *a, const void *b) {
    const mem_dev_install_t *x = a, *y = b;
    if (x->table != y->table)
        return (uintptr_t)x->table < (uintptr_t)y->table ? -1 : 1;
    return x->page < y->page ? -1 : x->page > y->page;
}
static void dev_inst_compact(memory_map_t *m) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < m->dev_inst_n; i++)
        if (MEM_ENTRY_IS_DEV(m->dev_inst[i].table[m->dev_inst[i].page]))
            m->dev_inst[k++] = m->dev_inst[i];
    qsort(m->dev_inst, k, sizeof *m->dev_inst, dev_inst_cmp);
    uint32_t u = 0;
    for (uint32_t i = 0; i < k; i++)
        if (u == 0 || dev_inst_cmp(&m->dev_inst[u - 1], &m->dev_inst[i]) != 0)
            m->dev_inst[u++] = m->dev_inst[i];
    m->dev_inst_n = u;
}

void memory_dev_entry_install(uintptr_t *table, uint32_t page, const mem_dev_desc_t *d) {
    memory_map_t *m = g_installed_map;
    if (!m || !table || !d || page >= g_page_count)
        return;
    GS_ASSERTF(m->dev_desc && d->ppage < (uint32_t)m->page_count && m->dev_desc[d->ppage] == d && d->valid,
               "device entry for page %u is not a live descriptor of the selected map", page);
    if (m->dev_inst_n == m->dev_inst_cap) {
        dev_inst_compact(m); // refills after TLB invalidations leave dead records
        if (m->dev_inst_n > m->dev_inst_cap / 2 || m->dev_inst_cap == 0) {
            uint32_t cap = m->dev_inst_cap ? m->dev_inst_cap * 2 : 1024;
            mem_dev_install_t *n = realloc(m->dev_inst, cap * sizeof *n);
            if (!n)
                return; // not recorded: not installed either
            m->dev_inst = n;
            m->dev_inst_cap = cap;
        }
    }
    m->dev_inst[m->dev_inst_n++] = (mem_dev_install_t){table, page};
    table[page] = (uintptr_t)d;
}

void memory_dev_entries_forget(const uintptr_t *table) {
    memory_map_t *m = g_installed_map;
    if (!m)
        return;
    uint32_t k = 0;
    for (uint32_t i = 0; i < m->dev_inst_n; i++)
        if (m->dev_inst[i].table != table)
            m->dev_inst[k++] = m->dev_inst[i];
    m->dev_inst_n = k;
}

void memory_dev_page_changed(uint32_t ppage) {
    memory_map_t *m = g_installed_map;
    if (!m || !m->dev_desc || ppage >= (uint32_t)m->page_count || !m->dev_desc[ppage])
        return; // never resolved: no entry can point at it
    mem_dev_desc_t *d = m->dev_desc[ppage];
    d->gen = m->dev_gen - 1; // stale: the next fill resolves afresh
    uint32_t k = 0;
    for (uint32_t i = 0; i < m->dev_inst_n; i++) {
        uintptr_t *t = m->dev_inst[i].table;
        uintptr_t e = t[m->dev_inst[i].page];
        if (!MEM_ENTRY_IS_DEV(e))
            continue; // the slot moved on: drop the record
        if (e == (uintptr_t)d) {
            t[m->dev_inst[i].page] = 0;
            continue;
        }
        m->dev_inst[k++] = m->dev_inst[i];
    }
    m->dev_inst_n = k;
}

void memory_dev_entries_flush(void) {
    memory_map_t *m = g_installed_map;
    if (!m)
        return;
    for (uint32_t i = 0; i < m->dev_inst_n; i++) {
        uintptr_t *slot = &m->dev_inst[i].table[m->dev_inst[i].page];
        if (MEM_ENTRY_IS_DEV(*slot))
            *slot = 0;
    }
    m->dev_inst_n = 0;
    m->dev_gen++; // every descriptor resolves afresh on its next fill
}

void memory_map_set_dev_resolver(memory_map_t *mem, memory_dev_resolver_t fn) {
    if (!mem)
        return;
    mem->dev_resolve = fn;
    if (g_installed_map == mem)
        memory_dev_entries_flush();
}

// Free the map's descriptors and install records (memory_map_delete).
static void dev_entries_free(memory_map_t *m) {
    if (m->dev_desc) {
        for (uint32_t p = 0; p < (uint32_t)m->page_count; p++)
            free(m->dev_desc[p]);
        free(m->dev_desc);
        m->dev_desc = NULL;
    }
    free(m->dev_inst);
    m->dev_inst = NULL;
    m->dev_inst_n = m->dev_inst_cap = 0;
}

// === Address decode: claims ===

// The claim of `level` covering `page`, or NULL
static const decode_claim_t *claim_at(const memory_map_t *m, int level, uint32_t page) {
    uint64_t a = (uint64_t)page << MEM_PAGE_SHIFT;
    for (int i = 0; i < m->n_claims; i++) {
        const decode_claim_t *c = &m->claims[i];
        uint64_t end = c->size ? (uint64_t)c->base + c->size : ((uint64_t)m->page_count << MEM_PAGE_SHIFT);
        if (c->level == level && a >= c->base && a < end)
            return c;
    }
    return NULL;
}

// Fold the two sides a resolution found into page `page`'s entry
static void decode_fold(page_entry_t *pe, const decode_side_t *rd, const decode_side_t *wr, uint32_t page) {
    memset(pe, 0, sizeof *pe);
    (void)page; // only the assertion below names it
    bool rdev = rd->kind == DECODE_DEVICE, wdev = wr->kind == DECODE_DEVICE;
    if (rdev || wdev) {
        // One device answers both directions: an entry has one handler set
        GS_ASSERTF(rdev && wdev && rd->dev == wr->dev && rd->dev_context == wr->dev_context,
                   "page $%05x decodes a device on one side only", page);
        pe->dev = rd->dev;
        pe->dev_context = rd->dev_context;
        pe->base_addr = rd->base_addr;
        return;
    }
    pe->host_rd = rd->kind == DECODE_HOST ? rd->host : NULL;
    pe->host_wr = wr->kind == DECODE_HOST ? wr->host : NULL;
    // A write side with no read side is not a page the entry describes
    GS_ASSERTF(pe->host_rd || !pe->host_wr, "page $%05x decodes host memory for writes only", page);
}

// A chunk marked whole (summary 2) gets its entries marked now
static void chunk_expand(uint32_t c) {
    if (!g_unres_chunk || g_unres_chunk[c] != 2)
        return;
    uint32_t first = c << UNRES_CHUNK_SHIFT, end = first + (1u << UNRES_CHUNK_SHIFT);
    if (end > g_page_count)
        end = g_page_count;
    for (uint32_t p = first; p < end; p++) {
        memset(&g_page_table[p], 0, sizeof g_page_table[p]);
        g_page_table[p].unresolved = 1;
    }
    g_unres_chunk[c] = 1;
}

// Resolve page `page` from the claims: each level's covering claim, highest
// first; a declined side falls through, and one declined everywhere is empty.
static void resolve_page(uint32_t page) {
    memory_map_t *m = g_installed_map;
    chunk_expand(page >> UNRES_CHUNK_SHIFT);
    page_entry_t *pe = &g_page_table[page];
    if (!pe->unresolved)
        return;
    decode_side_t rd = {0}, wr = {0};
    for (int level = DECODE_LEVELS - 1; level >= 0; level--) {
        if (rd.kind != DECODE_DECLINED && wr.kind != DECODE_DECLINED)
            break;
        const decode_claim_t *cl = m ? claim_at(m, level, page) : NULL;
        if (!cl)
            continue;
        decode_side_t r = {0}, w = {0};
        cl->resolve(cl->owner, page, &r, &w);
        if (rd.kind == DECODE_DECLINED)
            rd = r;
        if (wr.kind == DECODE_DECLINED)
            wr = w;
    }
    decode_fold(pe, &rd, &wr, page);
}

// Mark pages [first, end) unresolved: whole chunks by their summary byte,
// the edges entry by entry.  A marked entry is zeroed, so a reader that
// skipped the accessor would see nothing there, never a stale mapping.
static void mark_unresolved(memory_map_t *m, uint32_t first, uint32_t end) {
    if (end > (uint32_t)m->page_count)
        end = (uint32_t)m->page_count;
    uint32_t chunk = 1u << UNRES_CHUNK_SHIFT;
    for (uint32_t p = first; p < end;) {
        uint32_t c = p >> UNRES_CHUNK_SHIFT;
        uint32_t cfirst = c << UNRES_CHUNK_SHIFT, cend = cfirst + chunk;
        if (p == cfirst && cend <= end) {
            m->unres_chunk[c] = 2;
            p = cend;
            continue;
        }
        if (m->unres_chunk[c] != 2) {
            memset(&m->page_table[p], 0, sizeof m->page_table[p]);
            m->page_table[p].unresolved = 1;
            m->unres_chunk[c] = 1;
        }
        p++;
    }
}

// The end of a claim's range, in pages
static uint32_t claim_end_page(const memory_map_t *m, uint32_t base, uint32_t size) {
    uint64_t end = size ? ((uint64_t)base + size) >> MEM_PAGE_SHIFT : (uint64_t)m->page_count;
    return end > (uint64_t)m->page_count ? (uint32_t)m->page_count : (uint32_t)end;
}

// A claimed host window (memory_claim_host): `host_size` bytes from `host`,
// mirrored across the window
typedef struct host_window {
    struct host_window *next;
    uint32_t base;
    uint8_t *host;
    uint32_t host_size;
    bool writable;
} host_window_t;

// The window's page: its offset into the mirrored host bytes
static void host_window_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    host_window_t *w = owner;
    uint32_t off = ((page << MEM_PAGE_SHIFT) - w->base) % w->host_size;
    *rd = (decode_side_t){.kind = DECODE_HOST, .host = w->host + off};
    *wr = w->writable ? *rd : (decode_side_t){.kind = DECODE_EMPTY};
}

void memory_claim_host(memory_map_t *m, uint32_t base, uint32_t size, uint8_t *host, uint32_t host_size, bool writable,
                       uint8_t level, const char *name) {
    GS_ASSERTF(host && host_size && (host_size & MEM_PAGE_MASK) == 0, "host claim '%s' needs whole host pages",
               name ? name : "?");
    host_window_t *w = calloc(1, sizeof *w);
    GS_ASSERTF(w != NULL, "out of memory for host claim '%s'", name ? name : "?");
    *w = (host_window_t){
        .next = m->host_windows, .base = base, .host = host, .host_size = host_size, .writable = writable};
    m->host_windows = w;
    memory_claim(
        m, &(decode_claim_t){
               .owner = w, .base = base, .size = size, .level = level, .resolve = host_window_resolve, .name = name});
}

void memory_claim(memory_map_t *m, const decode_claim_t *claim) {
    GS_ASSERT(m && claim && claim->resolve && claim->level < DECODE_LEVELS);
    GS_ASSERTF((claim->base & MEM_PAGE_MASK) == 0 && (claim->size & MEM_PAGE_MASK) == 0,
               "claim '%s' is not page-aligned", claim->name ? claim->name : "?");
    uint32_t first = claim->base >> MEM_PAGE_SHIFT, end = claim_end_page(m, claim->base, claim->size);
    for (int i = 0; i < m->n_claims; i++) {
        const decode_claim_t *o = &m->claims[i];
        uint32_t ofirst = o->base >> MEM_PAGE_SHIFT, oend = claim_end_page(m, o->base, o->size);
        GS_ASSERTF(o->level != claim->level || oend <= first || end <= ofirst,
                   "claims '%s' and '%s' overlap at level %u", o->name ? o->name : "?", claim->name ? claim->name : "?",
                   (unsigned)claim->level);
        (void)ofirst, (void)oend; // the assertion's alone
    }
    if (m->n_claims == m->cap_claims) {
        int cap = m->cap_claims ? m->cap_claims * 2 : 16;
        decode_claim_t *n = realloc(m->claims, (size_t)cap * sizeof *n);
        GS_ASSERTF(n != NULL, "out of memory registering claim '%s'", claim->name ? claim->name : "?");
        m->claims = n;
        m->cap_claims = cap;
    }
    m->claims[m->n_claims++] = *claim;
    if (!m->unres_chunk) {
        m->unres_chunk = calloc(((size_t)m->page_count + 255) >> UNRES_CHUNK_SHIFT, 1);
        GS_ASSERTF(m->unres_chunk != NULL, "out of memory for the decode summary");
        if (g_installed_map == m)
            g_unres_chunk = m->unres_chunk;
    }
    mark_unresolved(m, first, end);
}

void memory_decode_changed(memory_map_t *m, uint32_t base, uint32_t size) {
    if (!m || !m->unres_chunk)
        return;
    uint32_t first = base >> MEM_PAGE_SHIFT, end = claim_end_page(m, base & ~(uint32_t)MEM_PAGE_MASK, size);
    mark_unresolved(m, first, end);
    if (g_installed_map != m)
        return; // a map that is not selected has no fast-path state in use
    uint32_t n = end > first ? end - first : 0;
    // The device-page descriptors resolved from the range
    if (n <= 256) {
        for (uint32_t p = first; p < end; p++)
            memory_dev_page_changed(p);
    } else {
        memory_dev_entries_flush();
    }
    // The fast-path arrays: the four entries per page for a small range with
    // the MMU off, the tracked sweep otherwise
    if (n <= 256 && !(g_mmu && g_mmu->enabled)) {
        for (uint32_t p = first; p < end; p++) {
            if (g_supervisor_read)
                g_supervisor_read[p] = 0;
            if (g_supervisor_write)
                g_supervisor_write[p] = 0;
            if (g_user_read)
                g_user_read[p] = 0;
            if (g_user_write)
                g_user_write[p] = 0;
            memory_write_refused_clear(p, MEM_WT_SUPER | MEM_WT_USER);
        }
    } else {
        memory_soa_invalidate();
        memory_write_refused_reset();
    }
    // The CPU's own translation caches
    if (m->cpu_hooks.decode_changed)
        m->cpu_hooks.decode_changed(m->cpu_hooks.ctx);
}

page_entry_t *memory_phys_page(uint32_t page) {
    return (g_page_table && page < g_page_count) ? pt(page) : NULL;
}

// === Physical host memory through the page table =============================

uint8_t *memory_phys_host(uint32_t phys, bool *writable) {
    const page_entry_t *pe = memory_phys_page(phys >> MEM_PAGE_SHIFT);
    uint8_t *host = NULL;
    bool w = false;
    if (pe && pe->host_rd) {
        host = pe->host_rd + (phys & MEM_PAGE_MASK);
        w = pe->host_wr == pe->host_rd;
    }
    if (writable)
        *writable = w;
    return host;
}

uint8_t memory_phys_read8(uint32_t phys) {
    const uint8_t *host = memory_phys_host(phys, NULL);
    return host ? *host : 0;
}

uint16_t memory_phys_read16(uint32_t phys) {
    // Byte by byte: the two bytes may sit in different regions (or the
    // second past the end of the first), and each is resolved on its own.
    return (uint16_t)(((uint16_t)memory_phys_read8(phys) << 8) | memory_phys_read8(phys + 1));
}

uint32_t memory_phys_read32(uint32_t phys) {
    const page_entry_t *pe = memory_phys_page(phys >> MEM_PAGE_SHIFT);
    if (pe && pe->host_rd && (phys & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 4)
        return LOAD_BE32(pe->host_rd + (phys & MEM_PAGE_MASK));
    if (!pe || !pe->host_rd)
        return 0;
    // Straddles a page (a descriptor is long-aligned, so never in a table
    // walk): byte by byte, each through the table
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4; i++)
        v = (v << 8) | memory_phys_read8(phys + i);
    return v;
}

bool memory_phys_write8(uint32_t phys, uint8_t value) {
    bool writable;
    uint8_t *host = memory_phys_host(phys, &writable);
    if (!host || !writable)
        return false; // unmapped, a device, or ROM
    memory_host_written(host, 1); // a bus master (the AV's DSP) writing over cached code
    *host = value;
    return true;
}

// All-or-nothing big-endian write of `size` bytes: every byte is resolved to
// writable host memory first, so a write that would fault part-way writes
// nothing rather than leaving the leading bytes changed.
static bool phys_write_n(uint32_t phys, uint32_t value, unsigned size) {
    uint8_t *host[4];
    for (unsigned i = 0; i < size; i++) {
        bool writable;
        host[i] = memory_phys_host(phys + i, &writable);
        if (!host[i] || !writable)
            return false; // unmapped, a device, or ROM: nothing written
    }
    for (unsigned i = 0; i < size; i++)
        *host[i] = (uint8_t)(value >> (8 * (size - 1 - i))); // most significant byte first
    return true;
}

bool memory_phys_write16(uint32_t phys, uint16_t value) {
    return phys_write_n(phys, value, 2);
}

bool memory_phys_write32(uint32_t phys, uint32_t value) {
    return phys_write_n(phys, value, 4);
}

void memory_page_set_host(uint32_t p, uint8_t *host, bool writable) {
    memory_page_set_split(p, host, writable ? host : NULL);
}

void memory_page_set_split(uint32_t p, uint8_t *rd, uint8_t *wr) {
    if (p >= g_page_count)
        return;
    // A push over a claimed page holds until the next decode change there;
    // the chunk is marked entry by entry first, so its expansion keeps it
    chunk_expand(p >> UNRES_CHUNK_SHIFT);
    memory_dev_page_changed(p);
    g_page_table[p].host_rd = rd;
    g_page_table[p].host_wr = wr;
    g_page_table[p].dev = NULL;
    g_page_table[p].dev_context = NULL;
    g_page_table[p].unresolved = 0;
}

void memory_page_set_device(uint32_t p, const memory_interface_t *iface, void *ctx, uint32_t base_addr) {
    if (p >= g_page_count)
        return;
    // A push over a claimed page holds until the next decode change there;
    // the chunk is marked entry by entry first, so its expansion keeps it
    chunk_expand(p >> UNRES_CHUNK_SHIFT);
    memory_dev_page_changed(p);
    g_page_table[p].host_rd = NULL;
    g_page_table[p].host_wr = NULL;
    g_page_table[p].dev = iface;
    g_page_table[p].dev_context = ctx;
    g_page_table[p].base_addr = base_addr;
    g_page_table[p].unresolved = 0;
}

void memory_page_clear(uint32_t p) {
    if (p >= g_page_count)
        return;
    // A push over a claimed page holds until the next decode change there;
    // the chunk is marked entry by entry first, so its expansion keeps it
    chunk_expand(p >> UNRES_CHUNK_SHIFT);
    memory_dev_page_changed(p);
    g_page_table[p].host_rd = NULL;
    g_page_table[p].host_wr = NULL;
    g_page_table[p].dev = NULL;
    g_page_table[p].dev_context = NULL;
    g_page_table[p].unresolved = 0;
}

// The direct dispatch: device offset from the descriptor, lane reversal as
// the PCI window applies it, the same width composition and logpoint notify
// as dev_read_n / dev_write_n.
static inline uint32_t dev_desc_read(const mem_dev_desc_t *d, uint32_t addr, unsigned size) {
    GS_ASSERTF(g_installed_map && g_installed_map->dev_desc && d->ppage < g_page_count &&
                   g_installed_map->dev_desc[d->ppage] == d && d->valid && d->gen == g_installed_map->dev_gen,
               "stale device entry at $%08X", addr);
    uint32_t off = addr & MEM_PAGE_MASK;
    uint32_t lv;
    if (__builtin_expect(g_mem_lines != NULL, 0) && line_read((d->ppage << MEM_PAGE_SHIFT) | off, size, &lv)) {
        logpoint_notify_device(addr, size, lv, false);
        return lv;
    }
    if (d->lane_reverse)
        off ^= 8u - size;
    page_entry_t pe = {.dev = d->iface, .dev_context = d->ctx};
    uint32_t sub = d->sub_base + off, v;
    if (size == 1)
        v = dev_raw8(&pe, sub);
    else if (size == 2) {
        v = dev_read16_raw(&pe, sub);
        if (d->lane_reverse)
            v = __builtin_bswap16((uint16_t)v);
    } else {
        v = dev_read32_raw(&pe, sub);
        if (d->lane_reverse)
            v = __builtin_bswap32(v);
    }
    logpoint_notify_device(addr, size, v, false);
    return v;
}

static inline void dev_desc_write(const mem_dev_desc_t *d, uint32_t addr, uint32_t value, unsigned size) {
    GS_ASSERTF(g_installed_map && g_installed_map->dev_desc && d->ppage < g_page_count &&
                   g_installed_map->dev_desc[d->ppage] == d && d->valid && d->gen == g_installed_map->dev_gen,
               "stale device entry at $%08X", addr);
    uint32_t off = addr & MEM_PAGE_MASK;
    if (__builtin_expect(g_mem_lines != NULL, 0) && line_write_store((d->ppage << MEM_PAGE_SHIFT) | off, size, value)) {
        logpoint_notify_device(addr, size, value, true);
        return;
    }
    if (d->lane_reverse)
        off ^= 8u - size;
    page_entry_t pe = {.dev = d->iface, .dev_context = d->ctx};
    uint32_t sub = d->sub_base + off;
    if (size == 1)
        dev_raw_w8(&pe, sub, (uint8_t)value);
    else if (size == 2)
        dev_write16_raw(&pe, sub, d->lane_reverse ? __builtin_bswap16((uint16_t)value) : (uint16_t)value);
    else
        dev_write32_raw(&pe, sub, d->lane_reverse ? __builtin_bswap32(value) : value);
    logpoint_notify_device(addr, size, value, true);
}

// A held line's way out (memory.h, mem_lines_t).  A resolved page goes
// straight to its handler, the lane reversal applied here as dev_desc_write
// applies it per access; any other device page goes to its interface (a PCI
// window, which does the same in window_write_line).  A handler without
// write_line gets the eight word writes the stores would have made.
static void line_write(mem_line_t *l) {
    l->dirty = 0;
    uint32_t ppage = l->phys >> MEM_PAGE_SHIFT;
    if (ppage >= g_page_count || !g_page_table)
        return;
    const mem_dev_desc_t *d = memory_dev_desc_for_page(ppage);
    page_entry_t pe;
    uint32_t sub;
    bool rev = false;
    if (d) {
        pe = (page_entry_t){.dev = d->iface, .dev_context = d->ctx};
        sub = d->sub_base + (l->phys & MEM_PAGE_MASK);
        rev = d->lane_reverse != 0;
    } else {
        pe = *pt(ppage);
        if (!pe.dev)
            return; // the page lost its device since the line was allocated
        sub = l->phys - pe.base_addr;
    }
    if (pe.dev->write_line) {
        uint8_t bus[MEM_LINE_SIZE];
        for (uint32_t i = 0; i < MEM_LINE_SIZE; i++)
            bus[i] = l->bytes[rev ? i ^ 7u : i];
        pe.dev->write_line(pe.dev_context, sub, bus);
        return;
    }
    for (uint32_t o = 0; o < MEM_LINE_SIZE; o += 4) {
        uint32_t v = LOAD_BE32(l->bytes + o);
        dev_write32_raw(&pe, rev ? sub + (o ^ 4u) : sub + o, rev ? __builtin_bswap32(v) : v);
    }
}

// Release `l`, writing it first if `write` and it is dirty.  It leaves the
// set before the write: the device's handler may touch memory.
static void line_release(mem_line_t *l, bool write) {
    bool out = write && l->dirty;
    l->held = 0;
    l->aged = 0;
    if (--g_mem_lines->count == 0)
        g_mem_lines = NULL;
    if (out)
        line_write(l);
    l->dirty = 0;
}

// The held line allocated at `ea` (dcbst, dcbf and dcbi name the line by
// effective address, as the guest does), or NULL.
static mem_line_t *line_at_ea(uint32_t ea) {
    if (!g_mem_lines)
        return NULL;
    ea &= ~(MEM_LINE_SIZE - 1u);
    for (uint32_t i = 0; i < MEM_LINES; i++)
        if (g_mem_lines->line[i].held && g_mem_lines->line[i].ea == ea)
            return &g_mem_lines->line[i];
    return NULL;
}

void memory_line_clean(uint32_t ea) {
    mem_line_t *l = line_at_ea(ea);
    if (!l)
        return;
    l->aged = 0;
    l->used = ++g_mem_lines->clock;
    if (l->dirty)
        line_write(l);
}

void memory_line_flush(uint32_t ea) {
    mem_line_t *l = line_at_ea(ea);
    if (l)
        line_release(l, true);
}

void memory_line_drop(uint32_t ea) {
    mem_line_t *l = line_at_ea(ea);
    if (l)
        line_release(l, false);
}

void memory_line_hold(mem_lines_t *set, uint32_t phys, uint32_t ea) {
    phys &= ~(MEM_LINE_SIZE - 1u);
    mem_line_t *l = NULL;
    if (g_mem_lines == set) {
        for (uint32_t i = 0; i < MEM_LINES && !l; i++)
            if (set->line[i].held && set->line[i].phys == phys)
                l = &set->line[i]; // already held: zeroed again
    }
    if (!l) {
        for (uint32_t i = 0; i < MEM_LINES && !l; i++)
            if (!set->line[i].held)
                l = &set->line[i];
        if (!l) { // full: evict the least recently used
            l = &set->line[0];
            for (uint32_t i = 1; i < MEM_LINES; i++)
                if (set->line[i].used - set->clock < l->used - set->clock)
                    l = &set->line[i];
            line_release(l, true);
        }
        set->count++;
        g_mem_lines = set;
    }
    l->phys = phys;
    l->ea = ea & ~(MEM_LINE_SIZE - 1u);
    l->held = 1;
    l->dirty = 1;
    l->aged = 0;
    l->used = ++set->clock;
    memset(l->bytes, 0, sizeof l->bytes);
}

void memory_lines_drop_all(mem_lines_t *set) {
    memset(set, 0, sizeof *set);
    if (g_mem_lines == set)
        g_mem_lines = NULL;
}

void memory_lines_age(void) {
    for (uint32_t i = 0; i < MEM_LINES && g_mem_lines; i++) {
        mem_line_t *l = &g_mem_lines->line[i];
        if (!l->held)
            continue;
        if (l->aged)
            line_release(l, true);
        else
            l->aged = 1;
    }
}

// Real-mode view on PowerPC machines: the supervisor tables are the physical
// identity view there, so a resolved device page can be planted at its own
// index (both directions: device pages carry no write protection).
static inline void dev_phys_install(uint32_t page) {
    if (g_mem_logpoint_page_count && g_mem_logpoint_page_count[page])
        return;
    if (g_mem_logpoint_phys_page_count && g_mem_logpoint_phys_page_count[page])
        return;
    const mem_dev_desc_t *d = memory_dev_desc_for_page(page);
    if (!d)
        return;
    memory_dev_entry_install(g_supervisor_read, page, d);
    memory_dev_entry_install(g_supervisor_write, page, d);
}

static inline __attribute__((always_inline)) uint32_t read_slow_n(uint32_t addr, unsigned size) {
    g_mem_slowpath_count++;
    PD_PROF_SLOW();
    g_mem_slowpath_hist[MEM_SLOWPATH_BUCKET(addr)]++;

    const bool supervisor = g_active_read == g_supervisor_read;

    // A device page planted in the table: dispatch straight to its handler.
    if (g_active_read && (addr >> MEM_PAGE_SHIFT) < g_page_count) {
        uintptr_t e = g_active_read[addr >> MEM_PAGE_SHIFT];
        if (e && !MEM_ENTRY_IS_RAM(e) && ((size == 1) || ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size)))
            return dev_desc_read((const mem_dev_desc_t *)e, addr, size);
    }

    // Lisa segment MMU owns translation, routing, and bus errors for Lisa/XL
    // machines (its SoA stays empty so every access reaches here).
    if (__builtin_expect(g_lisa_mmu != NULL, 0))
        return size == 1   ? lisa_mmu_read8(addr, supervisor)
               : size == 2 ? lisa_mmu_read16(addr, supervisor)
                           : lisa_mmu_read32(addr, supervisor);

    // A byte can never straddle a page, so this is constant-true for size 1.
    const bool in_page = (size == 1) || ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size);
    const uint32_t fill = size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu;

    uint32_t page = addr >> MEM_PAGE_SHIFT;
    page_entry_t *pe = pt(page);

    // Memory logpoint: page is forced to the slow path but backed by RAM/ROM.
    // Read through the MMU-translated host pointer, then notify the hook.
    uint8_t *lp_host;
    bool lp_writable;
    if (in_page && logpoint_lookup(addr, false, &lp_host, &lp_writable) && lp_host) {
        uint32_t v = load_be_n(lp_host, size);
        if (g_mem_logpoint_hook)
            g_mem_logpoint_hook(addr, size, v, false);
        return v;
    }

    // Lazy-install identity SoA for a host-backed page when the MMU is off.
    if (in_page && can_lazy_install(page, pe)) {
        rebuild_soa_page(page);
        return load_be_n(pe->host_rd + (addr & MEM_PAGE_MASK), size);
    }

    // Gate logical-device dispatch via dispatch_device_at_logical(): identity /
    // MMU-off / non-identity-to-device cases dispatch immediately; non-identity-
    // to-RAM (e.g. 24-bit Memory Manager flag-tagged master pointers $40xxxxxx
    // -> $00xxxxxx) falls through to the MMU walk below so the translated RAM
    // is read instead of returning ROM bytes from the $40000000 device window.
    if (pe->dev && in_page && dispatch_device_at_logical(addr, supervisor)) {
        if (g_mem_dev_entries_phys && supervisor && !g_mmu)
            dev_phys_install(page); // the next access dispatches from the table
        return dev_read_n(pe, addr, addr - pe->base_addr, size);
    }

    // With the MMU enabled, dispatch via the PHYSICAL address (after the table
    // walk) rather than the logical page-table entry -- otherwise a user-virtual
    // address whose upper byte coincides with a host MMIO range (virtual
    // $47f01000 hitting the IIfx ROM window at $40000000-$4FFFFFFF) silently
    // returns the device's value instead of faulting, and A/UX's copyin depends
    // on that fault to demand-page user pages.  A TT match means logical ==
    // physical, so the logical entry IS the right dispatch and the walk is
    // skipped -- kernel I/O is typically TT-mapped.  Cross-page accesses fall
    // through to the split below, whose halves handle the MMU correctly.
    if (g_mmu && g_mmu->enabled && in_page) {
        if (pe->dev && mmu_check_tt(g_mmu, addr, false, supervisor))
            return dev_read_n(pe, addr, addr - pe->base_addr, size);
        if (mmu_handle_fault(g_mmu, addr, false, supervisor)) {
            uintptr_t base = g_active_read[addr >> MEM_PAGE_SHIFT];
            if (MEM_ENTRY_IS_RAM(base))
                return load_be_n(MEM_ENTRY_HOST(base, addr), size);
            // SoA still 0: the physical page is a device, unmapped, or
            // logpointed.  Translate and dispatch on the PHYSICAL entry.
            uint32_t phys = mmu_translate_debug(g_mmu, addr, supervisor);
            uint32_t phys_page = phys >> MEM_PAGE_SHIFT;
            if (phys_page < g_page_count) {
                page_entry_t *phys_pe = pt(phys_page);
                if (phys_pe->dev)
                    return dev_read_n(phys_pe, addr, phys - phys_pe->base_addr, size);
            }
            // Re-check the logpoint now that mmu_handle_fault has run:
            // physical-space logpoints suppress the fill and need translation.
            if (logpoint_lookup(addr, false, &lp_host, &lp_writable) && lp_host) {
                uint32_t v = load_be_n(lp_host, size);
                if (g_mem_logpoint_hook)
                    g_mem_logpoint_hook(addr, size, v, false);
                return v;
            }
            // A cache-inhibited RAM page the 040 MMU kept off the fast path:
            // the read goes to the bus, so it pays the memory controller.
            if (g_uncached_read_cycles) {
                uint8_t *host = memory_phys_host(phys, NULL);
                if (host) {
                    memory_io_penalty(g_uncached_read_cycles);
                    return load_be_n(host, size);
                }
            }
        } else if (!g_bus_error_pending) {
            // MMU fault: invalid descriptor, unmapped physical, permission.
            g_bus_error_pending = true;
            g_bus_error_address = addr;
            g_bus_error_rw = true; // read
            g_bus_error_fc = supervisor ? 5 : 1;
            bus_fault_snapshot_regs(size);
            memory_end_sprint(g_bus_error_instr_ptr); // force decoder loop exit
        }
        return fill; // unmapped physical reads $FF
    }

    // MMU disabled: logical == physical, dispatch by logical page-table entry.
    if (pe->dev && in_page)
        return dev_read_n(pe, addr, addr - pe->base_addr, size);

    if (size == 1) {
        // Nothing answered.  Inside the board's bus-error window the watchdog
        // fires; outside it the bus floats to the pull-ups and reads $FF.  The
        // window used to be consulted only on the transparent-translation path,
        // so with the MMU disabled -- most of POST -- an unpopulated slot read
        // $FF and never faulted.
        //
        // $FF on a float matches real 68k Mac hardware and is load-bearing for
        // ROM RAM sizing (write pattern, read back $FF, find the boundary) and
        // for the POST memory test.
        if (memory_addr_faults_when_unmapped(addr))
            memory_signal_bus_error(addr, false);
        return 0xFF;
    }

    // Cross-page, or host memory at a page boundary: split into two halves.
    // Real hardware splits too -- MC68030UM Table 7-6 gives a misaligned long
    // two or more bus cycles -- and each half re-enters here in-page.
    uint32_t hi = size == 2 ? memory_read_uint8(addr) : memory_read_uint16(addr);
    uint32_t lo =
        size == 2 ? memory_read_uint8((addr + 1) & g_address_mask) : memory_read_uint16((addr + 2) & g_address_mask);
    return (hi << (size * 4)) | lo;
}

uint8_t memory_read_uint8_slow(uint32_t addr) {
    return (uint8_t)read_slow_n(addr, 1);
}
uint16_t memory_read_uint16_slow(uint32_t addr) {
    return (uint16_t)read_slow_n(addr, 2);
}
uint32_t memory_read_uint32_slow(uint32_t addr) {
    return read_slow_n(addr, 4);
}

// === Side-effect-free debug reads ==========================================
//
// An inspection reads a device through its peek_* (memory_interface_t): what
// the guest's read would return, with none of the read's side effects.  A
// device without peek_* has none to avoid, so its read_* serves.  A missing
// width composes from the narrower peek, as the guest path composes reads.
static inline uint8_t dev_peek8(const page_entry_t *pe, uint32_t off) {
    return pe->dev->peek_uint8 ? pe->dev->peek_uint8(pe->dev_context, off) : dev_raw8(pe, off);
}
static inline uint16_t dev_peek16(const page_entry_t *pe, uint32_t off) {
    if (pe->dev->peek_uint16)
        return pe->dev->peek_uint16(pe->dev_context, off);
    if (pe->dev->peek_uint8)
        return (uint16_t)((dev_peek8(pe, off) << 8) | dev_peek8(pe, off + 1));
    return dev_read16_raw(pe, off);
}
static inline uint32_t dev_peek32(const page_entry_t *pe, uint32_t off) {
    if (pe->dev->peek_uint32)
        return pe->dev->peek_uint32(pe->dev_context, off);
    if (pe->dev->peek_uint16 || pe->dev->peek_uint8)
        return ((uint32_t)dev_peek16(pe, off) << 16) | dev_peek16(pe, off + 2);
    return dev_read32_raw(pe, off);
}

static inline uint32_t debug_dev_read(const page_entry_t *pe, uint32_t phys, unsigned size) {
    // Same NULL-safety as the dev_read*/dev_write* wrappers: the debugger must
    // never be the thing that takes the host down.
    uint32_t off = phys - pe->base_addr;
    return size == 1 ? dev_peek8(pe, off) : size == 2 ? dev_peek16(pe, off) : dev_peek32(pe, off);
}

// memory.poke is a real write -- it has the write's effect on the device --
// but it is not a guest bus cycle, so a transfer error the device answers
// with is not the guest's to take.  A pending fault makes
// memory_signal_bus_error a no-op, so the write runs with one "pending" and
// the guest's own state is put back after.
static inline void debug_dev_write(const page_entry_t *pe, uint32_t phys, unsigned size, uint32_t value) {
    uint32_t off = phys - pe->base_addr;
    bool pending = g_bus_error_pending;
    g_bus_error_pending = true;
    if (size == 1)
        dev_raw_w8(pe, off, (uint8_t)value);
    else if (size == 2)
        dev_write16_raw(pe, off, (uint16_t)value);
    else
        dev_write32_raw(pe, off, value);
    g_bus_error_pending = pending;
}

// Used by the shell's inspection commands (memory.peek/.dump/.read_cstring,
// find.*).  Examining guest memory MUST NOT perturb guest execution and MUST
// NOT crash on a bad address.  The normal memory_read_uint* helpers run the
// full CPU path: mmu_handle_fault populates the SoA/TLB and, on a FAILED walk,
// the caller latches g_bus_error_pending — which injects a spurious bus error
// into the next instruction the guest runs (so a stray `memory.peek` of an
// unmapped address silently corrupts execution).  These debug variants instead:
//   - translate logical->physical via the side-effect-free mmu_translate_checked,
//   - read host RAM/ROM directly, or dispatch the device read so device
//     registers stay inspectable (e.g. NuBus video regs in iicx-video-modes),
//   - return an all-ones sentinel for unmapped/invalid pages,
//   - never call mmu_handle_fault, never touch the SoA cache or g_bus_error_pending.
//
// One size-generic body serves the three widths; the exported accessors are
// thin wrappers.  An access that straddles a page splits into two halves
// (a long into two words, a word into two bytes), each re-entering here.
static uint32_t debug_read_n(uint32_t addr, unsigned size) {
    addr &= g_address_mask;
    bool super = g_active_read == g_supervisor_read;
    if (__builtin_expect(g_lisa_mmu != NULL, 0))
        return lisa_mmu_debug_read(addr, size, super);
    uint32_t ones = size == 4 ? 0xFFFFFFFFu : (1u << (size * 8)) - 1; // the unmapped sentinel
    // Single-page reads hit the device's own width handler
    if ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size) {
        uint32_t phys = addr;
        if (g_mmu && g_mmu->enabled && !mmu_translate_checked(g_mmu, addr, super, &phys))
            return ones;
        uint32_t page = phys >> MEM_PAGE_SHIFT;
        if (page < g_page_count) {
            page_entry_t *pe = pt(page);
            if (pe->host_rd) {
                const uint8_t *hp = pe->host_rd + (phys & MEM_PAGE_MASK);
                return size == 1 ? LOAD_BE8(hp) : size == 2 ? LOAD_BE16(hp) : LOAD_BE32(hp);
            }
            if (pe->dev)
                return debug_dev_read(pe, phys, size);
        }
        return ones;
    }
    // Straddles a page: compose from the two halves
    unsigned half = size / 2;
    uint32_t hi = debug_read_n(addr, half);
    uint32_t lo = debug_read_n(addr + half, half);
    return (hi << (half * 8)) | lo;
}

uint8_t memory_debug_read_uint8(uint32_t addr) {
    return (uint8_t)debug_read_n(addr, 1);
}

uint16_t memory_debug_read_uint16(uint32_t addr) {
    return (uint16_t)debug_read_n(addr, 2);
}

uint32_t memory_debug_read_uint32(uint32_t addr) {
    return debug_read_n(addr, 4);
}

uint32_t memory_debug_read_phys(uint32_t phys, unsigned size, bool *ok) {
    if (ok)
        *ok = false;
    if (size != 1 && size != 2 && size != 4)
        return 0;
    // The Lisa's physical main memory is not the logical page table: its
    // own MMU owns the RAM (and its I/O and ROM spaces have no physical name).
    if (__builtin_expect(g_lisa_mmu != NULL, 0))
        return lisa_mmu_debug_read_phys(phys, size, ok);
    uint32_t value = 0;
    for (unsigned i = 0; i < size; i++) { // byte-wise: an access may straddle pages
        uint32_t a = phys + i;
        uint32_t page = a >> MEM_PAGE_SHIFT;
        if (page >= g_page_count)
            return 0;
        page_entry_t *pe = pt(page);
        uint8_t b;
        if (pe->host_rd)
            b = pe->host_rd[a & MEM_PAGE_MASK];
        else if (pe->dev)
            b = (uint8_t)debug_dev_read(pe, a, 1);
        else
            return 0; // unmapped
        value = (value << 8) | b;
    }
    if (ok)
        *ok = true;
    return value;
}

// Bulk side-effect-free read of `len` bytes into `dst`.  Copies whole spans out
// of a page's host backing with memcpy when possible (RAM/ROM, no MMU, no Lisa,
// no device), and falls back to the per-byte path across page boundaries or for
// MMU/device/unmapped pages — so the result is byte-for-byte identical to
// calling memory_debug_read_uint8() len times, only far cheaper for the common
// contiguous-RAM case.  Never faults the guest.
void memory_debug_read_block(uint32_t addr, uint8_t *dst, uint32_t len) {
    while (len) {
        uint32_t a = addr & g_address_mask;
        uint32_t off = a & MEM_PAGE_MASK;
        uint32_t chunk = MEM_PAGE_SIZE - off; // stay within one page per iteration
        if (chunk > len)
            chunk = len;
        // Try to memcpy the whole chunk straight out of the page's host backing.
        // Translate through the MMU per page (offset preserved, so the chunk
        // stays inside one physical page) so this stays fast in 32-bit mode too.
        if (__builtin_expect(g_lisa_mmu == NULL, 1)) {
            uint32_t phys = a;
            bool ok = !(g_mmu && g_mmu->enabled) ||
                      mmu_translate_checked(g_mmu, a, g_active_read == g_supervisor_read, &phys);
            if (ok) {
                uint32_t page = phys >> MEM_PAGE_SHIFT;
                if (page < g_page_count) {
                    page_entry_t *pe = pt(page);
                    if (pe->host_rd && !pe->dev) {
                        memcpy(dst, pe->host_rd + (phys & MEM_PAGE_MASK), chunk);
                        dst += chunk;
                        addr += chunk;
                        len -= chunk;
                        continue;
                    }
                }
            }
        }
        // Device / unmapped / Lisa MMU / translation miss: exact per-byte path.
        for (uint32_t i = 0; i < chunk; i++)
            dst[i] = memory_debug_read_uint8(a + i);
        dst += chunk;
        addr += chunk;
        len -= chunk;
    }
}

// Side-effect-free debug writes (memory.poke) — symmetric to the debug reads:
// translate via mmu_translate_checked, write host RAM (if writable) or dispatch
// the device write, drop ROM/unmapped silently, and NEVER fault or latch
// g_bus_error_pending (a stray poke must not inject a bus error into the guest).
// Returns true if the byte landed in writable host RAM / a device.
//
// One size-generic body, like debug_read_n; a straddling write splits into
// two halves and succeeds only if both land.
static bool debug_write_n(uint32_t addr, unsigned size, uint32_t value) {
    addr &= g_address_mask;
    bool super = g_active_write == g_supervisor_write;
    if (__builtin_expect(g_lisa_mmu != NULL, 0))
        return lisa_mmu_debug_write(addr, size, super, value);
    if ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size) {
        uint32_t phys = addr;
        if (g_mmu && g_mmu->enabled && !mmu_translate_checked(g_mmu, addr, super, &phys))
            return false;
        uint32_t page = phys >> MEM_PAGE_SHIFT;
        if (page < g_page_count) {
            page_entry_t *pe = pt(page);
            if (pe->host_rd || pe->host_wr) {
                if (!pe->host_wr)
                    return false; // ROM/VROM — drop silently
                // The write side: on a split page (the ROM overlay) the
                // write lands where the guest's would, never in the ROM.
                uint8_t *hp = pe->host_wr + (phys & MEM_PAGE_MASK);
                memory_host_written(hp, size);
                if (size == 1)
                    STORE_BE8(hp, (uint8_t)value);
                else if (size == 2)
                    STORE_BE16(hp, (uint16_t)value);
                else
                    STORE_BE32(hp, value);
                return true;
            }
            if (pe->dev) {
                debug_dev_write(pe, phys, size, value);
                return true;
            }
        }
        return false;
    }
    // Straddles a page: write both halves, then report whether both landed
    unsigned half = size / 2;
    bool a = debug_write_n(addr, half, value >> (half * 8));
    bool b = debug_write_n(addr + half, half, value & ((1u << (half * 8)) - 1));
    return a && b;
}

bool memory_debug_write_uint8(uint32_t addr, uint8_t value) {
    return debug_write_n(addr, 1, value);
}

bool memory_debug_write_uint16(uint32_t addr, uint16_t value) {
    return debug_write_n(addr, 2, value);
}

bool memory_debug_write_uint32(uint32_t addr, uint32_t value) {
    return debug_write_n(addr, 4, value);
}

// Slow path for 8-bit writes: device I/O, MMU TLB miss, or unmapped
// One body for memory_write_uint{8,16,32}_slow -- the write-side twin of
// read_slow_n above, and the same reasoning applies: `size` is a compile-time
// constant, so the in-page guard and every `size ==` test fold away, and the
// fast path is untouched because it falls out to these rather than calling
// them.
static inline __attribute__((always_inline)) void store_be_n(uint8_t *p, uint32_t value, unsigned size) {
    if (size == 1)
        STORE_BE8(p, value);
    else if (size == 2)
        STORE_BE16(p, value);
    else
        STORE_BE32(p, value);
}
// As dev_read_n: the held line is checked with `addr` as the physical address.
static inline __attribute__((always_inline)) void dev_write_n(const page_entry_t *pe, uint32_t addr, uint32_t off,
                                                              uint32_t value, unsigned size) {
    if (__builtin_expect(g_mem_lines != NULL, 0) && line_write_store(addr, size, value)) {
        logpoint_notify_device(addr, size, value, true);
        return;
    }
    if (size == 1)
        dev_write8(pe, addr, off, (uint8_t)value);
    else if (size == 2)
        dev_write16(pe, addr, off, (uint16_t)value);
    else
        dev_write32(pe, addr, off, value);
}

static inline __attribute__((always_inline)) void write_slow_n(uint32_t addr, uint32_t value, unsigned size) {
    g_mem_slowpath_count++;
    PD_PROF_SLOW();
    g_mem_slowpath_hist[MEM_SLOWPATH_BUCKET(addr)]++;

    const bool supervisor = g_active_write == g_supervisor_write;

    // A device page planted in the table: dispatch straight to its handler.
    if (g_active_write && (addr >> MEM_PAGE_SHIFT) < g_page_count) {
        uintptr_t e = g_active_write[addr >> MEM_PAGE_SHIFT];
        if (e && !MEM_ENTRY_IS_RAM(e) && ((size == 1) || ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size))) {
            dev_desc_write((const mem_dev_desc_t *)e, addr, value, size);
            return;
        }
    }

    // Lisa segment MMU owns translation, routing and bus errors for Lisa/XL.
    if (__builtin_expect(g_lisa_mmu != NULL, 0)) {
        if (size == 1)
            lisa_mmu_write8(addr, supervisor, (uint8_t)value);
        else if (size == 2)
            lisa_mmu_write16(addr, supervisor, (uint16_t)value);
        else
            lisa_mmu_write32(addr, supervisor, value);
        return;
    }

    // A byte can never straddle a page, so this is constant-true for size 1.
    const bool in_page = (size == 1) || ((addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size);

    uint32_t page = addr >> MEM_PAGE_SHIFT;
    page_entry_t *pe = pt(page);

    // Memory logpoint: forced slow path for a RAM write on a logged page.
    uint8_t *lp_host;
    bool lp_writable;
    if (in_page && logpoint_lookup(addr, true, &lp_host, &lp_writable) && lp_host && lp_writable) {
        code_write_notify(lp_host, size);
        store_be_n(lp_host, value, size);
        if (g_mem_logpoint_hook)
            g_mem_logpoint_hook(addr, size, value, true);
        return;
    }

    // Lazy-install identity SoA for a writable host-backed page when the MMU is
    // off.  Read-only pages (ROM) still drop the write via the fall-through.
    if (in_page && can_lazy_install(page, pe)) {
        rebuild_soa_page(page);
        if (pe->host_wr) {
            code_write_notify(pe->host_wr + (addr & MEM_PAGE_MASK), size);
            store_be_n(pe->host_wr + (addr & MEM_PAGE_MASK), value, size);
        }
        return;
    }

    // Gate logical-device dispatch (24-bit Mac OS master-pointer fix -- see
    // dispatch_device_at_logical above).
    if (pe->dev && in_page && dispatch_device_at_logical(addr, supervisor)) {
        if (g_mem_dev_entries_phys && supervisor && !g_mmu)
            dev_phys_install(page); // the next access dispatches from the table
        dev_write_n(pe, addr, addr - pe->base_addr, value, size);
        return;
    }

    // With the MMU enabled the device lookup must use the PHYSICAL address --
    // otherwise a user-virtual address whose upper byte coincides with a host
    // MMIO range (virtual $47f01000 hitting the IIfx ROM window at physical
    // $40000000-$4FFFFFFF) silently absorbs the write through the device's noop
    // handler and never reaches the walk.  A/UX's copyout depends on that walk
    // faulting on unmapped user pages so its handler can demand-page them in;
    // hiding the fault makes realvtop return 0 and p_blt overwrite virtual $0,
    // the kernel exception vectors.  A TT match means logical == physical, so
    // the logical pe->dev IS the right dispatch and the walk is skipped.
    if (g_mmu && g_mmu->enabled && in_page) {
        if (pe->dev && mmu_check_tt(g_mmu, addr, true, supervisor)) {
            dev_write_n(pe, addr, addr - pe->base_addr, value, size);
            return;
        }
        // A store the switch core completes through a live write entry --
        // one only the code-page marks took away -- completes the same way
        // here, as the ATC hit it is: no table walk, so no U/M write-back
        // or MMUSR change the switch run would not make (A/UX ages its
        // pages by U).  The page's read entry maps the same host bytes.
        if (memory_write_refused(page, supervisor)) {
            uintptr_t rbase = (supervisor ? g_supervisor_read : g_user_read)[page];
            if (MEM_ENTRY_IS_RAM(rbase)) {
                uint8_t *host = MEM_ENTRY_HOST(rbase, addr);
                // The page left the code set since (its block was evicted or
                // demoted): the entry the switch core holds comes back.
                if (!memory_host_is_code(host)) {
                    memory_write_alias_note(page, host, supervisor ? MEM_WT_SUPER : MEM_WT_USER);
                    (supervisor ? g_supervisor_write : g_user_write)[page] = rbase;
                    memory_write_refused_clear(page, supervisor ? MEM_WT_SUPER : MEM_WT_USER);
                }
                code_write_notify(host, size);
                store_be_n(host, value, size);
                return;
            }
        }
        if (mmu_handle_fault(g_mmu, addr, true, supervisor)) {
            uintptr_t base = g_active_write[addr >> MEM_PAGE_SHIFT];
            if (MEM_ENTRY_IS_RAM(base)) {
                store_be_n(MEM_ENTRY_HOST(base, addr), value, size);
                return;
            }
            // SoA still 0: the physical page is a device, unmapped, or covered
            // by a logpoint.  Translate and dispatch on the PHYSICAL entry.
            uint32_t phys = mmu_translate_debug(g_mmu, addr, supervisor);
            uint32_t phys_page = phys >> MEM_PAGE_SHIFT;
            if (phys_page < g_page_count) {
                page_entry_t *phys_pe = pt(phys_page);
                if (phys_pe->dev) {
                    dev_write_n(phys_pe, addr, phys - phys_pe->base_addr, value, size);
                    return;
                }
            }
            // Re-check the logpoint now the fault has run: physical-space
            // logpoints are only detectable after mmu_translate_debug.
            if (logpoint_lookup(addr, true, &lp_host, &lp_writable) && lp_host && lp_writable) {
                code_write_notify(lp_host, size);
                store_be_n(lp_host, value, size);
                if (g_mem_logpoint_hook)
                    g_mem_logpoint_hook(addr, size, value, true);
                return;
            }
            // Code page: the write entry stays suppressed by the mark, so
            // the store lands here -- invalidate the cached code, then
            // complete it through the physical host pointer.
            {
                uint8_t *cp_host = memory_phys_host(phys & ~(uint32_t)MEM_PAGE_MASK, NULL);
                if (cp_host && memory_phys_writable(phys) && memory_host_is_code(cp_host)) {
                    code_write_notify(cp_host + (phys & MEM_PAGE_MASK), size);
                    store_be_n(cp_host + (phys & MEM_PAGE_MASK), value, size);
                    return;
                }
            }
            // Unmapped physical but no fault: drop the write.
        } else if (!g_bus_error_pending) {
            // MMU fault: invalid descriptor, unmapped physical, permission.
            g_bus_error_pending = true;
            g_bus_error_address = addr;
            g_bus_error_rw = false; // write
            g_bus_error_fc = supervisor ? 5 : 1;
            bus_fault_snapshot_regs(size);
            memory_end_sprint(g_bus_error_instr_ptr); // force decoder loop exit
        }
        return;
    }

    // MMU disabled: logical == physical, dispatch by logical page-table entry.
    if (pe->dev && in_page) {
        dev_write_n(pe, addr, addr - pe->base_addr, value, size);
        return;
    }

    if (size == 1)
        return; // nothing answered: the write is dropped

    // Cross-page, or host memory at a page boundary: split into two halves.
    if (size == 2) {
        memory_write_uint8(addr, (uint8_t)(value >> 8));
        memory_write_uint8((addr + 1) & g_address_mask, (uint8_t)value);
    } else {
        memory_write_uint16(addr, (uint16_t)(value >> 16));
        memory_write_uint16((addr + 2) & g_address_mask, (uint16_t)value);
    }
}

void memory_write_uint8_slow(uint32_t addr, uint8_t value) {
    write_slow_n(addr, value, 1);
}
void memory_write_uint16_slow(uint32_t addr, uint16_t value) {
    write_slow_n(addr, value, 2);
}
void memory_write_uint32_slow(uint32_t addr, uint32_t value) {
    write_slow_n(addr, value, 4);
}

// A run of byte writes, as `len` calls of memory_write_uint8_slow would
// make them.  Where a page is a device page planted in the table -- the
// branch write_slow_n takes first -- the bytes go to its handler without
// re-deciding that per byte; with no held cache line and no logpoint hook
// (the per-access work dev_desc_write does besides dispatching) they go
// straight to the device's byte handler.  Anything else takes the full slow
// path.  For bus masters streaming into device memory (pci_dma_write).
void memory_write_bytes_slow(uint32_t addr, const uint8_t *bytes, uint32_t len) {
    while (len) {
        uint32_t page = addr >> MEM_PAGE_SHIFT;
        uintptr_t e = (g_active_write && page < g_page_count) ? g_active_write[page] : 0;
        if (!e || MEM_ENTRY_IS_RAM(e)) {
            write_slow_n(addr, *bytes, 1);
            addr++;
            bytes++;
            len--;
            continue;
        }
        const mem_dev_desc_t *d = (const mem_dev_desc_t *)e;
        uint32_t chunk = MEM_PAGE_SIZE - (addr & MEM_PAGE_MASK);
        if (chunk > len)
            chunk = len;
        g_mem_slowpath_count += chunk;
        g_mem_slowpath_hist[MEM_SLOWPATH_BUCKET(addr)] += chunk;
        // The first byte the full way (which also checks the entry is live).
        dev_desc_write(d, addr, bytes[0], 1);
        uint32_t i = 1;
        if (!g_mem_lines && !g_mem_logpoint_hook && d->iface->write_uint8) {
            uint32_t off = addr & MEM_PAGE_MASK;
            // A write that remaps the page ends the run; the rest re-decide.
            for (; i < chunk && g_active_write[page] == e; i++)
                d->iface->write_uint8(d->ctx, d->sub_base + ((off + i) ^ (d->lane_reverse ? 7u : 0u)), bytes[i]);
        } else {
            for (; i < chunk && g_active_write[page] == e; i++)
                dev_desc_write(d, addr + i, bytes[i], 1);
        }
        addr += i;
        bytes += i;
        len -= i;
    }
}

// Read memory at the given address with specified size (1, 2, or 4 bytes)
uint32_t memory_read(unsigned int size, uint32_t addr) {
    switch (size) {
    case 1:
        return memory_read_uint8(addr);
    case 2:
        return memory_read_uint16(addr);
    case 4:
        return memory_read_uint32(addr);
    default:
        // Not a guest bus width: log it in every build, not just debug
        LOG(0, "memory_read: unsupported size %u at $%08X", size, addr);
        return 0;
    }
}

// Write memory at the given address with specified size (1, 2, or 4 bytes)
void memory_write(unsigned int size, uint32_t addr, uint32_t value) {
    switch (size) {
    case 1:
        memory_write_uint8(addr, (uint8_t)value);
        break;
    case 2:
        memory_write_uint16(addr, (uint16_t)value);
        break;
    case 4:
        memory_write_uint32(addr, (uint32_t)value);
        break;
    default:
        LOG(0, "memory_write: unsupported size %u at $%08X", size, addr);
        break;
    }
}

// ============================================================================
// Memory Logpoint Helpers
// ============================================================================

// Rebuild SoA entries for a single page from the cold-path page_entry_t.
// Called when a page's logpoint refcount returns to zero, so the fast path
// can resume direct access.  For MMU-mapped pages, the TLB fill will happen
// lazily on the next access (we simply leave the SoA entry zero).
//
// Also called from the memory_*_slow paths to lazy-install identity mappings
// for host-backed pages when the MMU is disabled — replaces the eager-fill
// loop that used to live in mmu_invalidate_tlb. Safe to call from anywhere;
// no-ops when the page can't take a direct identity mapping (MMU enabled,
// device page, unmapped page, or page covered by a memory logpoint).
static void rebuild_soa_page(uint32_t p) {
    if (p >= g_page_count)
        return;
    page_entry_t *pe = pt(p);
    // MMU-mapped pages rebuild themselves via mmu_handle_fault on next access.
    if (g_mmu && g_mmu->enabled)
        return;
    if (!pe->host_rd || pe->dev)
        return; // device/unmapped: leave SoA at 0 so the slow path takes over
    if (g_mem_logpoint_page_count && g_mem_logpoint_page_count[p])
        return; // logpoint: must keep SoA = 0 to fire the hook on every access
    // Identity fill: logical page == physical page, so the physical
    // logpoint count applies directly too.
    if (g_mem_logpoint_phys_page_count && g_mem_logpoint_phys_page_count[p])
        return;
    uint32_t guest_base = p << MEM_PAGE_SHIFT;
    uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)pe->host_rd - guest_base);
    if (g_supervisor_read)
        g_supervisor_read[p] = adjusted;
    if (g_user_read && !g_user_soa_reserved)
        g_user_read[p] = adjusted;
    if (pe->host_wr) {
        uintptr_t wadjusted = MEM_RAM_ENTRY((uintptr_t)pe->host_wr - guest_base);
        uintptr_t wadj = memory_write_fill(p, pe->host_wr, wadjusted,
                                           MEM_WT_SUPER | (g_user_soa_reserved ? 0u : MEM_WT_USER)); // 0 on a code page
        if (g_supervisor_write)
            g_supervisor_write[p] = wadj;
        if (g_user_write && !g_user_soa_reserved)
            g_user_write[p] = wadj;
    }
    tlb_track_page(p); // ensure the next mmu_invalidate_tlb zeroes this entry
}

// ============================================================================
// SoA population tracking (for fast invalidation)
// ============================================================================

// Instead of zeroing all 1M+ page entries on every TLB invalidation (32 MB of
// memset on a 32-bit address space), the selected map lists which pages have
// been populated and only those are zeroed.  Typical working sets are
// ~2000-3000 pages (8-12 MB of RAM + ROM + VRAM), reducing invalidation cost
// from O(address_space) to O(working_set).  The list grows on demand up to
// TLB_TRACK_LIMIT entries, so only a working set past that (512 MB of touched
// pages) falls back to the full memset.
#define TLB_TRACK_INITIAL 8192
#define TLB_TRACK_LIMIT   (1u << 17)

// Zero all four SoA arrays of the selected map.
static void soa_zero_all(void) {
    size_t sz = (size_t)g_page_count * sizeof(uintptr_t);
    if (g_supervisor_read)
        memset(g_supervisor_read, 0, sz);
    if (g_supervisor_write)
        memset(g_supervisor_write, 0, sz);
    if (g_user_read)
        memset(g_user_read, 0, sz);
    if (g_user_write)
        memset(g_user_write, 0, sz);
}

// Start a fresh (empty, exact) list: every SoA entry is zero right now.
static void tlb_track_reset(memory_map_t *m) {
    m->track_count = 0;
    m->track_overflow = false;
}

void tlb_track_page(uint32_t page_index) {
    memory_map_t *m = g_installed_map;
    if (!m || m->track_overflow)
        return; // no map, or already in zero-everything mode
    if (m->track_count >= m->track_cap) {
        uint32_t cap = m->track_cap ? m->track_cap * 2 : TLB_TRACK_INITIAL;
        uint32_t *grown = cap <= TLB_TRACK_LIMIT ? realloc(m->track_page, (size_t)cap * sizeof(uint32_t)) : NULL;
        if (!grown) {
            m->track_overflow = true; // past the limit (or out of memory): zero everything next time
            return;
        }
        m->track_page = grown;
        m->track_cap = cap;
    }
    m->track_page[m->track_count++] = page_index;
}

void memory_soa_invalidate(void) {
    memory_map_t *m = g_installed_map;
    if (!m || m->track_overflow) {
        soa_zero_all();
    } else {
        for (uint32_t i = 0; i < m->track_count; i++) {
            uint32_t p = m->track_page[i];
            if (p >= g_page_count)
                continue;
            if (g_supervisor_read)
                g_supervisor_read[p] = 0;
            if (g_supervisor_write)
                g_supervisor_write[p] = 0;
            if (g_user_read)
                g_user_read[p] = 0;
            if (g_user_write)
                g_user_write[p] = 0;
        }
    }
    if (m)
        tlb_track_reset(m);
}

// Count one logpoint armed (+1) or disarmed (-1) on the installed map and
// refresh the slow path's alias.  A disarm with nothing armed is a no-op.
static void logpoints_active_adjust(int delta) {
    memory_map_t *m = g_installed_map;
    if (!m || (delta < 0 && m->logpoints_active == 0))
        return;
    m->logpoints_active += (uint32_t)delta;
    g_mem_logpoints_active = m->logpoints_active;
}

void memory_logpoint_install(uint32_t start_page, uint32_t end_page) {
    if (!g_mem_logpoint_page_count)
        return;
    logpoints_active_adjust(+1);
    for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
        if (g_mem_logpoint_page_count[p] < 0xFFFF)
            g_mem_logpoint_page_count[p]++;
        else
            GS_ASSERTF(false, "logpoint refcount saturated on page %u", p);
        // Zero the SoA entries to force slow path for this page
        if (g_supervisor_read)
            g_supervisor_read[p] = 0;
        if (g_supervisor_write)
            g_supervisor_write[p] = 0;
        if (g_user_read)
            g_user_read[p] = 0;
        if (g_user_write)
            g_user_write[p] = 0;
    }
    if (g_mem_map_changed)
        g_mem_map_changed(); // CPU-side caches must drop bypassing entries
}

void memory_logpoint_uninstall(uint32_t start_page, uint32_t end_page) {
    if (!g_mem_logpoint_page_count)
        return;
    logpoints_active_adjust(-1);
    for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
        if (g_mem_logpoint_page_count[p])
            g_mem_logpoint_page_count[p]--;
        if (g_mem_logpoint_page_count[p] == 0)
            rebuild_soa_page(p);
    }
    if (g_mem_map_changed)
        g_mem_map_changed(); // CPU-side caches must drop bypassing entries
}

void memory_logpoint_install_phys(uint32_t start_page, uint32_t end_page) {
    if (!g_mem_logpoint_phys_page_count)
        return;
    logpoints_active_adjust(+1);
    for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
        if (g_mem_logpoint_phys_page_count[p] < 0xFFFF)
            g_mem_logpoint_phys_page_count[p]++;
        else
            GS_ASSERTF(false, "logpoint phys refcount saturated on page %u", p);
    }
    // We can't cheaply enumerate which logical pages currently alias the
    // watched physical pages, so conservatively invalidate the entire SoA
    // arrays.  All logical pages re-walk on next access, and the fill path
    // (mmu_fill_soa_entry) suppresses any alias hitting the watched physical.
    // One-time cost at install; fast-path unaffected once entries repopulate.
    memory_write_refused_reset();
    soa_zero_all();
    // Every entry is zero now, so the population list starts over exact.
    if (g_installed_map)
        tlb_track_reset(g_installed_map);
    if (g_mem_map_changed)
        g_mem_map_changed(); // CPU-side caches must drop bypassing entries
}

void memory_logpoint_uninstall_phys(uint32_t start_page, uint32_t end_page) {
    if (!g_mem_logpoint_phys_page_count)
        return;
    logpoints_active_adjust(-1);
    for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
        if (g_mem_logpoint_phys_page_count[p])
            g_mem_logpoint_phys_page_count[p]--;
    }
    // No need to rebuild SoA entries; they refill lazily on next access.
    if (g_mem_map_changed)
        g_mem_map_changed(); // CPU-side caches must drop bypassing entries
}

// ============================================================================
// Code-page coherence (memory.h "Code-page coherence")
// ============================================================================

// Drop every code region (new memory map): the marks go with the image.
static void code_regions_reset(void) {
    for (int i = 0; i < g_mem_code_region_count; i++) {
        free(g_mem_code_regions[i].marks);
        g_mem_code_regions[i].marks = NULL;
        free(g_mem_code_regions[i].alias);
        free(g_mem_code_regions[i].alias_over);
        g_mem_code_regions[i].alias = NULL;
        g_mem_code_regions[i].alias_over = NULL;
        g_mem_code_regions[i].base = NULL;
        g_mem_code_regions[i].size = 0;
    }
    g_mem_code_region_count = 0;
}

int memory_code_region_register(uint8_t *base, uintptr_t size) {
    if (!base || size == 0 || g_mem_code_region_count >= MEM_CODE_REGIONS_MAX)
        return -1;
    int i = g_mem_code_region_count;
    g_mem_code_regions[i].base = base;
    g_mem_code_regions[i].size = size;
    g_mem_code_regions[i].marks = (uint8_t *)calloc((size + MEM_PAGE_SIZE - 1) >> MEM_PAGE_SHIFT, 1);
    if (!g_mem_code_regions[i].marks)
        return -1;
    g_mem_code_region_count = i + 1;
    return i;
}

// ---- The refused-write record (memory.h) ----

#define REFUSED_LIST_MAX 4096

void memory_write_refused_set(uint32_t page_index, unsigned tables) {
    memory_map_t *m = g_installed_map;
    if (!m || page_index >= (uint32_t)m->page_count || !tables)
        return;
    if (!m->write_refused) {
        m->write_refused = (uint8_t *)calloc((size_t)m->page_count, 1);
        m->refused_pages = (uint32_t *)malloc(REFUSED_LIST_MAX * sizeof(uint32_t));
        if (!m->write_refused || !m->refused_pages) {
            free(m->write_refused);
            free(m->refused_pages);
            m->write_refused = NULL;
            m->refused_pages = NULL;
            return;
        }
    }
    if (!m->write_refused[page_index]) {
        if (m->refused_count < REFUSED_LIST_MAX)
            m->refused_pages[m->refused_count++] = page_index;
        else
            m->refused_overflow = true;
    }
    m->write_refused[page_index] |= (uint8_t)tables;
}

void memory_write_refused_clear(uint32_t page_index, unsigned tables) {
    memory_map_t *m = g_installed_map;
    if (m && m->write_refused && page_index < (uint32_t)m->page_count)
        m->write_refused[page_index] &= (uint8_t)~tables;
}

void memory_write_refused_reset(void) {
    memory_map_t *m = g_installed_map;
    if (!m || !m->write_refused)
        return;
    if (m->refused_overflow)
        memset(m->write_refused, 0, (size_t)m->page_count);
    else
        for (uint32_t i = 0; i < m->refused_count; i++)
            m->write_refused[m->refused_pages[i]] = 0;
    m->refused_count = 0;
    m->refused_overflow = false;
}

bool memory_write_refused(uint32_t page_index, bool supervisor) {
    memory_map_t *m = g_installed_map;
    return m && m->write_refused && page_index < (uint32_t)m->page_count &&
           (m->write_refused[page_index] & (supervisor ? MEM_WT_SUPER : MEM_WT_USER));
}

// The write table a MEM_WT_* bit names, and the refused-write record's
// bits for it (the extra table has none).
static uintptr_t *alias_table(unsigned bit) {
    return bit == MEM_WT_SUPER ? g_supervisor_write : bit == MEM_WT_USER ? g_user_write : g_mem_extra_write;
}

// True when one of record `rec`'s tables still maps its logical page onto
// `host_page`.
static bool alias_live(uint32_t rec, const uint8_t *host_page) {
    uint32_t lpage = rec & 0xFFFFFu;
    if (lpage >= g_page_count)
        return false;
    for (unsigned bit = MEM_WT_SUPER; bit <= MEM_WT_EXTRA; bit <<= 1) {
        uintptr_t *arr = (rec >> 20) & bit ? alias_table(bit) : NULL;
        if (arr && MEM_ENTRY_IS_RAM(arr[lpage]) &&
            MEM_ENTRY_HOST(arr[lpage], (uintptr_t)lpage << MEM_PAGE_SHIFT) == host_page)
            return true;
    }
    return false;
}

#define MEM_ALIAS_SLOTS 4

// Add a record for logical page `page_index` and tables `mask` to region
// page `page` of region `g` (its slots allocated).
static void alias_add(mem_code_region_t *g, uint32_t page, uint32_t page_index, uint32_t mask) {
    if (g->alias_over[page])
        return;
    if (page_index > 0xFFFFFu) {
        g->alias_over[page] = 1; // no room in a record: marks scan for this page
        return;
    }
    uint32_t rec = (mask << 20) | page_index;
    uint32_t *slot = &g->alias[(size_t)page * MEM_ALIAS_SLOTS];
    int empty = -1;
    for (int i = 0; i < MEM_ALIAS_SLOTS; i++) {
        if (!slot[i]) {
            if (empty < 0)
                empty = i;
        } else if ((slot[i] & 0xFFFFFu) == page_index) {
            slot[i] |= rec; // the same logical page: one record, its tables merged
            return;
        }
    }
    if (empty >= 0) {
        slot[empty] = rec;
        return;
    }
    // Full: reuse a record whose tables no longer map the page.
    const uint8_t *host_page = g->base + ((uintptr_t)page << MEM_PAGE_SHIFT);
    for (int i = 0; i < MEM_ALIAS_SLOTS; i++)
        if (!alias_live(slot[i], host_page)) {
            slot[i] = rec;
            return;
        }
    g->alias_over[page] = 1; // more live aliases than slots: marks scan for this page
}

// Record every write entry the selected tables already hold into region
// `g` (entries planted before its slots existed, e.g. before the region was
// registered), scanning only the chunks that ever held a write entry.
static void alias_populate(mem_code_region_t *g) {
    if (!g_mem_soa_chunk)
        return;
    uint32_t chunks = (g_page_count + 255) / 256;
    for (unsigned bit = MEM_WT_SUPER; bit <= MEM_WT_EXTRA; bit <<= 1) {
        uintptr_t *arr = alias_table(bit);
        if (!arr)
            continue;
        for (uint32_t c = 0; c < chunks; c++) {
            if (!g_mem_soa_chunk[c])
                continue;
            uint32_t p0 = c << 8, p1 = p0 + 256;
            if (p1 > g_page_count)
                p1 = g_page_count;
            for (uint32_t p = p0; p < p1; p++) {
                uintptr_t e = arr[p];
                if (!MEM_ENTRY_IS_RAM(e))
                    continue;
                const uint8_t *h = MEM_ENTRY_HOST(e, (uintptr_t)p << MEM_PAGE_SHIFT);
                if (h >= g->base && (uintptr_t)(h - g->base) < g->size)
                    alias_add(g, (uint32_t)((uintptr_t)(h - g->base) >> MEM_PAGE_SHIFT), p, bit);
            }
        }
    }
}

void memory_write_alias_note(uint32_t page_index, const uint8_t *host, unsigned tables) {
    uint32_t page;
    int r = memory_code_region_of(host, &page);
    if (r < 0)
        return; // never a code page
    mem_code_region_t *g = &g_mem_code_regions[r];
    if (!g->alias) {
        uint32_t pages = (uint32_t)((g->size + MEM_PAGE_SIZE - 1) >> MEM_PAGE_SHIFT);
        g->alias = calloc((size_t)pages * MEM_ALIAS_SLOTS, sizeof *g->alias);
        g->alias_over = calloc(pages, 1);
        if (!g->alias || !g->alias_over) {
            free(g->alias);
            free(g->alias_over);
            g->alias = NULL; // every mark in this region scans
            g->alias_over = NULL;
            return;
        }
        alias_populate(g);
    }
    alias_add(g, page, page_index, tables ? (tables & (MEM_WT_SUPER | MEM_WT_USER)) : MEM_WT_EXTRA);
}

// Zero every write entry of `arr` that maps its logical page onto host_page,
// scanning only the chunks that ever held a write entry; each zeroed entry is
// noted for `table` in the refused-write record.
static void zero_write_aliases(uintptr_t *arr, unsigned table, const uint8_t *host_page) {
    if (!arr || !g_mem_soa_chunk)
        return;
    uint32_t chunks = (g_page_count + 255) / 256;
    for (uint32_t c = 0; c < chunks; c++) {
        if (!g_mem_soa_chunk[c])
            continue;
        uint32_t p0 = c << 8, p1 = p0 + 256;
        if (p1 > g_page_count)
            p1 = g_page_count;
        for (uint32_t p = p0; p < p1; p++) {
            uintptr_t e = arr[p];
            if (MEM_ENTRY_IS_RAM(e) && MEM_ENTRY_HOST(e, (uintptr_t)p << MEM_PAGE_SHIFT) == host_page) {
                arr[p] = 0; // stores must take the slow path from now on
                memory_write_refused_set(p, table);
            }
        }
    }
}

void memory_code_page_mark_owner(const uint8_t *host_page, uint8_t owner) {
    uint32_t page;
    int r = memory_code_region_of(host_page, &page);
    if (r < 0)
        return; // outside every region
    uint8_t was = g_mem_code_regions[r].marks[page];
    g_mem_code_regions[r].marks[page] = was | owner;
    if (was)
        return; // already a code page: its write entries are gone
    // Every logical alias currently holding a write entry for these bytes
    // loses it; refills consult the mark (memory_write_fill).  Every write
    // entry was planted through memory_write_fill, which noted its slot: the
    // page's records name them, unless the page outgrew its slots.
    mem_code_region_t *g = &g_mem_code_regions[r];
    if (!g->alias || g->alias_over[page]) {
        zero_write_aliases(g_supervisor_write, MEM_WT_SUPER, host_page);
        zero_write_aliases(g_user_write, MEM_WT_USER, host_page);
        zero_write_aliases(g_mem_extra_write, 0, host_page);
        return;
    }
    const uint32_t *slot = &g->alias[(size_t)page * MEM_ALIAS_SLOTS];
    for (int i = 0; i < MEM_ALIAS_SLOTS; i++) {
        uint32_t lpage = slot[i] & 0xFFFFFu;
        if (!slot[i] || lpage >= g_page_count)
            continue;
        for (unsigned bit = MEM_WT_SUPER; bit <= MEM_WT_EXTRA; bit <<= 1) {
            uintptr_t *arr = (slot[i] >> 20) & bit ? alias_table(bit) : NULL;
            uintptr_t e = arr ? arr[lpage] : 0;
            if (MEM_ENTRY_IS_RAM(e) && MEM_ENTRY_HOST(e, (uintptr_t)lpage << MEM_PAGE_SHIFT) == host_page) {
                arr[lpage] = 0; // stores must take the slow path from now on
                memory_write_refused_set(lpage, bit == MEM_WT_EXTRA ? 0 : bit);
            }
        }
    }
}

void memory_code_page_unmark_owner(const uint8_t *host_page, uint8_t owner) {
    uint32_t page;
    int r = memory_code_region_of(host_page, &page);
    if (r >= 0)
        g_mem_code_regions[r].marks[page] &= (uint8_t)~owner; // write entries refill lazily once unmarked
}

void memory_host_written(const uint8_t *host, uint32_t len) {
    if (len == 0)
        return;
    // Pages are region-relative (the image is not 4 KB-aligned on the
    // host): walk the range by region page; only marked pages reach the
    // hook.  A range never spans two regions.
    uint32_t page;
    int r = memory_code_region_of(host, &page);
    if (r < 0)
        return;
    const uint8_t *base = g_mem_code_regions[r].base;
    const uint8_t *end = host + len;
    const uint8_t *p = host;
    while (p < end) {
        uint32_t in_page = MEM_PAGE_SIZE - (uint32_t)((uintptr_t)(p - base) & MEM_PAGE_MASK);
        uint32_t n = (uint32_t)(end - p) < in_page ? (uint32_t)(end - p) : in_page;
        if (memory_host_is_code(p)) {
            g_mem_code_write_count++;
            if (g_mem_code_written_hook)
                g_mem_code_written_hook(p, n);
        }
        p += n;
    }
}

// ============================================================================
// Operations
// ============================================================================

// Add a memory-mapped device to the memory map (linked list + page table)
void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *device) {
    // Add to linked list (for memory_map_print / memory_map_remove)
    mapping_t *map = (mapping_t *)calloc(1, sizeof(mapping_t));
    GS_ASSERTF(map != NULL, "memory_map_add: out of memory allocating mapping for '%s'", name ? name : "?");

    map->name = strdup(name ? name : "");
    GS_ASSERTF(map->name != NULL, "memory_map_add: out of memory duplicating name '%s'", name ? name : "?");
    map->device = device;
    map->addr = addr;
    map->size = size;
    map->memory_interface = *iface;

    map->next = mem->map;
    mem->map = map;

    // Three registration mistakes that used to be silent.  All three are
    // init-only, so the cost is nil, and each one produced a mapping that
    // LOOKED registered -- it is in the linked list above and memory_map_print
    // shows it -- while claiming the wrong pages or none at all.
    //
    // 1. WRAP.  end_page is computed from `addr + size - 1` masked to the
    //    address space.  If that overflows 32 bits, or exceeds the 24-bit
    //    mask on a Plus or Lisa, end_page comes out BELOW start_page, the
    //    loop body never runs, and the region claims nothing.
    //    bart_claim_empty(cfg, 0xD0000000, 0x10000000, ...) sits one slot
    //    away from this.
    // 2. SUB-PAGE.  A region smaller than a page claims the whole page, so
    //    two sub-page devices sharing one page silently collide -- the
    //    second wins for the entire page, including the first one's bytes.
    // 3. OVERLAP.  A later registration overwrites an earlier one's page
    //    entries with no diagnostic, while the earlier mapping stays in the
    //    list.  That layering-by-call-order is load-bearing and documented
    //    only in prose (bart.c, "BEFORE nubus_map_slots: every window is
    //    claimed empty here"), and bart.c records a real bug
    //    caused by getting it wrong.
    if (size == 0)
        LOG(0, "memory_map_add('%s'): zero size at $%08X claims no pages", name ? name : "?", addr);
    if (addr + size - 1 < addr)
        LOG(0, "memory_map_add('%s'): $%08X + $%08X wraps the address space; the region will claim no pages",
            name ? name : "?", addr, size);
    // Measured across every ROM in tests/data: exactly one hit, the IIfx's
    // JMFB registering a 1 KB register window ('JMFB regs' at $F9200000+$400).
    // It claims the whole 4 KB page and nothing else is in that page today,
    // so it is a risk rather than a fault -- which is what level 2 is for.
    if ((addr & (MEM_PAGE_SIZE - 1)) != 0 || (size & (MEM_PAGE_SIZE - 1)) != 0)
        LOG(2,
            "memory_map_add('%s'): $%08X+$%08X is not page-aligned; it claims whole pages and can collide with a "
            "neighbour in the same page",
            name ? name : "?", addr, size);

    // Populate page table entries for the device's address range
    if (g_page_table) {
        uint32_t start_page = (addr & map_space_mask()) >> MEM_PAGE_SHIFT;
        uint32_t end_page = ((addr + size - 1) & map_space_mask()) >> MEM_PAGE_SHIFT;
        assert(start_page < g_page_count && "device start address exceeds page table bounds");
        if (end_page < start_page)
            LOG(0, "memory_map_add('%s'): page range $%X..$%X is inverted; the region claims no pages",
                name ? name : "?", start_page, end_page);
        for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
            // Overlap: another device already owns this page.  Layering by
            // call order is intentional in places, so this is a log and not
            // a refusal -- but it must be visible.
            if (pt(p)->dev && pt(p)->dev != &map->memory_interface)
                LOG(2, "memory_map_add('%s'): page $%X was already claimed by a device at $%08X; replacing it",
                    name ? name : "?", p, g_page_table[p].base_addr);
            // AoS cold-path: register device handler
            memory_page_set_device(p, &map->memory_interface, device, addr);

            // SoA fast-path: zero entries force slow path for device I/O
            if (g_supervisor_read)
                g_supervisor_read[p] = 0;
            if (g_supervisor_write)
                g_supervisor_write[p] = 0;
            if (g_user_read)
                g_user_read[p] = 0;
            if (g_user_write)
                g_user_write[p] = 0;
        }
    }
    if (g_mem_map_changed)
        g_mem_map_changed(); // fetch caches hold host pointers the SoA cannot evict
}

// Clear page-table entries for [addr, addr+size) that point at `iface_ptr`.
// Called by memory_map_remove before freeing the mapping so the page table
// stops dereferencing a freed memory_interface.
static void clear_page_table_for_mapping(uint32_t addr, uint32_t size, const memory_interface_t *iface_ptr) {
    if (!g_page_table || size == 0)
        return;
    uint32_t start_page = (addr & map_space_mask()) >> MEM_PAGE_SHIFT;
    uint32_t end_page = ((addr + size - 1) & map_space_mask()) >> MEM_PAGE_SHIFT;
    for (uint32_t p = start_page; p <= end_page && p < g_page_count; p++) {
        if (pt(p)->dev == iface_ptr) {
            memory_page_clear(p);
            g_page_table[p].base_addr = 0;
        }
    }
    if (g_mem_map_changed)
        g_mem_map_changed(); // ditto: a freed window may still be cached by PC
}

// Remove a memory-mapped device from the memory map: the mapping is found by
// device and address, and its own size is used
void memory_map_remove(memory_map_t *memory_map, uint32_t addr, void *device) {
    if (!memory_map || !memory_map->map)
        return; // empty list — nothing to remove
    mapping_t *map = memory_map->map;

    if (map->device == device && map->addr == addr) {
        clear_page_table_for_mapping(map->addr, map->size, &map->memory_interface);
        free(map->name);
        memory_map->map = map->next;
        free(map);
    } else
        while (map->next != NULL) {
            if (map->next->device == device && map->next->addr == addr) {
                mapping_t *tmp = map->next;
                clear_page_table_for_mapping(tmp->addr, tmp->size, &tmp->memory_interface);
                free(map->next->name);
                map->next = map->next->next;
                free(tmp);
                break;
            } else
                map = map->next;
        }
}

uint8_t *ram_native_pointer(memory_map_t *mem, uint32_t addr) {
    return mem->image + addr;
}

uint32_t memory_ram_size(memory_map_t *mem) {
    return mem ? mem->ram_size : 0;
}

const char *memory_rom_filename(memory_map_t *mem) {
    return mem ? mem->rom_filename : NULL;
}

// Direct read access to the ROM region (read-only). Returns NULL if the
// memory map has no ROM bytes loaded yet.
const uint8_t *memory_rom_bytes(memory_map_t *mem) {
    return (mem && mem->image) ? mem->image + mem->ram_size : NULL;
}

uint32_t memory_rom_size(memory_map_t *mem) {
    return mem ? mem->rom_size : 0;
}

// ============================================================================
// Lifecycle: Page Table Population
// ============================================================================

// Populate page table entries for RAM (writable) and ROM (read-only) regions.
// RAM pages cover [0, ram_size); ROM pages cover [rom_start_addr, rom_region_end)
// with mirroring: guest ROM addresses wrap at rom_size within the host buffer.
// Called from machine-specific layout callbacks (e.g. plus_memory_layout_init).
void memory_populate_pages(memory_map_t *mem, uint32_t rom_start_addr, uint32_t rom_region_end) {
    if (!g_page_table || !mem->image)
        return;

    uint32_t ram_size = mem->ram_size;
    uint32_t rom_size = mem->rom_size;

    // RAM pages: 0x000000 – ram_size (writable, direct access)
    uint32_t ram_pages = ram_size >> MEM_PAGE_SHIFT;
    for (uint32_t p = 0; p < ram_pages && p < g_page_count; p++) {
        assert((p << MEM_PAGE_SHIFT) < ram_size && "RAM page index out of bounds");
        uint8_t *host_ptr = mem->image + (p << MEM_PAGE_SHIFT);
        uint32_t guest_base = p << MEM_PAGE_SHIFT;
        uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)host_ptr - guest_base);

        // AoS cold-path entry (device dispatch)
        memory_page_set_host(p, host_ptr, true);

        // SoA fast-path entries: RAM is readable and writable by all
        // (write entries refused on a code page — memory_write_fill)
        uintptr_t wadj = memory_write_fill(p, host_ptr, adjusted, MEM_WT_SUPER | MEM_WT_USER);
        if (g_supervisor_read)
            g_supervisor_read[p] = adjusted;
        if (g_supervisor_write)
            g_supervisor_write[p] = wadj;
        if (g_user_read)
            g_user_read[p] = adjusted;
        if (g_user_write)
            g_user_write[p] = wadj;
        memory_logpoint_guard_page(p);
    }

    // ROM pages: rom_start_addr – rom_region_end (read-only, mirrored)
    // On Mac hardware, address line A17 (relative to ROM base) distinguishes ROM from I/O:
    //   offset % (2*rom_size) in [0, rom_size)       → ROM content
    //   offset % (2*rom_size) in [rom_size, 2*rom_size) → I/O / undefined (left unmapped)
    // This produces ROM mirrors at every 2*rom_size (256 KB for the 128 KB Plus ROM),
    // matching the old flat-buffer copy loop: addr += 2 * ROM_SIZE.
    uint32_t rom_start_page = (rom_start_addr & g_address_mask) >> MEM_PAGE_SHIFT;
    uint32_t rom_end_page = (rom_region_end & g_address_mask) >> MEM_PAGE_SHIFT;
    uint32_t rom_pages = rom_size >> MEM_PAGE_SHIFT; // content pages per ROM copy
    uint32_t mirror_stride = rom_pages * 2; // mirror cycle in pages (A17 stride)

    // Protect against a zero-length ROM (degenerate case)
    if (rom_pages == 0)
        return;

    for (uint32_t p = rom_start_page; p < rom_end_page && p < g_page_count; p++) {
        uint32_t offset_in_cycle = (p - rom_start_page) % mirror_stride;
        if (offset_in_cycle >= rom_pages)
            continue; // interleaved I/O / undefined range — leave page unmapped (returns 0)
        uint8_t *host_ptr = mem->image + ram_size + (offset_in_cycle << MEM_PAGE_SHIFT);
        uint32_t guest_base = p << MEM_PAGE_SHIFT;
        uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)host_ptr - guest_base);

        // AoS cold-path entry
        memory_page_set_host(p, host_ptr, false);

        // SoA fast-path entries: ROM is read-only (write entries stay 0 → slow path)
        if (g_supervisor_read)
            g_supervisor_read[p] = adjusted;
        if (g_user_read)
            g_user_read[p] = adjusted;
        memory_logpoint_guard_page(p);
    }
}

// Populate page-table entries for a RAM-mirror region.  Each page in
// [mirror_start, mirror_end) is set up as a full read+write alias of RAM at
// (guest_page << MEM_PAGE_SHIFT) % ram_size.  This models the physical
// address-bus wraparound on a Macintosh Plus: high address bits beyond the
// installed RAM range are undecoded, so accesses in the unmapped gap fold
// down into actual RAM.  The Plus ROM relies on this for its exception save
// area at $3FFC80, which physically points into installed RAM on any Plus
// with less than 4 MB.
void memory_populate_ram_mirror(memory_map_t *mem, uint32_t mirror_start, uint32_t mirror_end) {
    if (!g_page_table || !mem->image || mem->ram_size == 0)
        return;
    if (mirror_end <= mirror_start)
        return;

    uint32_t ram_size = mem->ram_size;
    uint32_t start_page = (mirror_start & g_address_mask) >> MEM_PAGE_SHIFT;
    uint32_t end_page = (mirror_end & g_address_mask) >> MEM_PAGE_SHIFT;

    for (uint32_t p = start_page; p < end_page && p < g_page_count; p++) {
        uint32_t guest_base = p << MEM_PAGE_SHIFT;
        uint32_t ram_off = guest_base % ram_size;
        uint8_t *host_ptr = mem->image + ram_off;
        uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)host_ptr - guest_base);

        // AoS cold-path entry: same RAM image, just aliased at a different
        // guest base.  Marked writable so the slow path treats it like RAM.
        memory_page_set_host(p, host_ptr, true);

        // SoA fast-path: full read+write on both supervisor and user sides
        // (write entries refused on a code page — memory_write_fill).
        uintptr_t wadj = memory_write_fill(p, host_ptr, adjusted, MEM_WT_SUPER | MEM_WT_USER);
        if (g_supervisor_read)
            g_supervisor_read[p] = adjusted;
        if (g_supervisor_write)
            g_supervisor_write[p] = wadj;
        if (g_user_read)
            g_user_read[p] = adjusted;
        if (g_user_write)
            g_user_write[p] = wadj;
        memory_logpoint_guard_page(p);
    }
}

// ============================================================================
// Lifecycle: Constructor
// ============================================================================
// Selection: the fast-path aliases
// ============================================================================

// Change the CPU's address decode on `mem` at run time (see memory.h).
void memory_map_set_cpu_decode(memory_map_t *mem, uint32_t cpu_address_mask, memory_bus_err_window_t bus_err) {
    if (!mem)
        return;
    mem->cpu_address_mask = cpu_address_mask & mem->address_mask; // never wider than the page table
    mem->bus_err = bus_err;
    if (g_installed_map != mem)
        return; // memory_map_select aliases both when the map is selected
    g_address_mask = mem->cpu_address_mask;
    g_bus_err_lo = bus_err.lo;
    g_bus_err_hi = bus_err.hi;
}

void memory_map_select(memory_map_t *mem) {
    memory_map_t *prev = g_installed_map;
    g_installed_map = mem;
    g_page_table = mem ? mem->page_table : NULL;
    g_unres_chunk = mem ? mem->unres_chunk : NULL;
    g_page_count = mem ? (uint32_t)mem->page_count : 0;
    g_address_mask = mem ? mem->cpu_address_mask : 0;
    g_supervisor_read = mem ? mem->supervisor_read : NULL;
    g_supervisor_write = mem ? mem->supervisor_write : NULL;
    g_user_read = mem ? mem->user_read : NULL;
    g_user_write = mem ? mem->user_write : NULL;
    // Supervisor until the CPU picks the active pair: a 68K at its next
    // sprint, the PowerPC through its selected hook below.
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    g_mem_logpoint_page_count = mem ? mem->logpoint_page_count : NULL;
    g_mem_logpoint_phys_page_count = mem ? mem->logpoint_phys_page_count : NULL;
    g_mem_logpoints_active = mem ? mem->logpoints_active : 0;
    g_mem_soa_chunk = mem ? mem->soa_chunk : NULL;
    // Code-page coherence: the selected map's image is code region 0 (unit
    // tests register theirs after it).  Another map is other host bytes:
    // its regions and marks go, and the generation bump makes the predecode
    // pool start over.  Re-selecting the same map changes nothing.
    if (mem != prev) {
        code_regions_reset();
        if (mem)
            memory_code_region_register(mem->image, (uintptr_t)mem->ram_size + mem->rom_size);
        g_mem_map_generation++;
    }
    g_bus_err_lo = mem ? mem->bus_err.lo : MEMORY_BUS_ERR_NONE.lo;
    g_bus_err_hi = mem ? mem->bus_err.hi : MEMORY_BUS_ERR_NONE.hi;
    g_user_soa_reserved = mem ? mem->cpu_hooks.user_soa_reserved : false;
    g_mem_dev_entries_phys = mem ? mem->cpu_hooks.dev_entries_phys : false;
    g_mem_map_changed = mem ? mem->cpu_hooks.map_changed : NULL;
    g_mem_logical_xlate = mem ? mem->cpu_hooks.logical_xlate : NULL;
    g_mem_logical_xlate_ctx = mem ? mem->cpu_hooks.ctx : NULL;
    g_mem_host_fill = mem ? mem->host_fill : NULL;
    g_mmu = mem ? mem->pmmu : NULL;
    g_lisa_mmu = mem ? mem->lisa_mmu : NULL;
    if (mem && mem->cpu_hooks.selected)
        mem->cpu_hooks.selected(mem->cpu_hooks.ctx);
}

void memory_map_set_cpu_hooks(memory_map_t *mem, const memory_cpu_hooks_t *hooks) {
    mem->cpu_hooks = *hooks;
    if (g_installed_map == mem)
        memory_map_select(mem);
}

void memory_map_set_host_fill(memory_map_t *mem, void (*fill)(uint32_t page_index, uint8_t *host_ptr, bool writable)) {
    mem->host_fill = fill;
    if (g_installed_map == mem)
        g_mem_host_fill = fill;
}

void memory_map_set_pmmu(memory_map_t *mem, struct mmu_state *mmu) {
    mem->pmmu = mmu;
    if (g_installed_map == mem)
        g_mmu = mmu;
}

void memory_map_set_lisa_mmu(memory_map_t *mem, struct lisa_mmu *mmu) {
    mem->lisa_mmu = mmu;
    if (g_installed_map == mem)
        g_lisa_mmu = mmu;
}

// === Host-backed regions on the bus map ======================================

// Fill one host window through the hook, page by page.
static void host_fill_region(uint8_t *host_ptr, uint32_t phys_base, uint32_t size, bool writable) {
    for (uint32_t off = 0; off < size; off += MEM_PAGE_SIZE)
        g_mem_host_fill((phys_base + off) >> MEM_PAGE_SHIFT, host_ptr + off, writable);
}

// Record a window in the map's list; re-registration of the same window
// replaces its record.  False when the list is full.
static bool host_region_record(memory_map_t *sel, uint8_t *host, uint32_t phys_base, uint32_t size, bool writable,
                               bool alias) {
    for (int i = 0; i < sel->host_fill_count; i++) {
        mem_host_fill_region_t *r = &sel->host_fill_regions[i];
        if (r->phys_base == phys_base && r->size == size) {
            r->host = host;
            r->writable = writable;
            r->alias = alias;
            return true;
        }
    }
    if (sel->host_fill_count >= MEM_HOST_FILL_MAX) {
        LOG(0, "memory_map_host_region: list full (%d); region $%08X+$%X not recorded", MEM_HOST_FILL_MAX, phys_base,
            size);
        return false;
    }
    sel->host_fill_regions[sel->host_fill_count++] = (mem_host_fill_region_t){
        .host = host, .phys_base = phys_base, .size = size, .writable = writable, .alias = alias};
    return true;
}

// Runs only at machine build, on the map under construction -- the selected
// one, whose page-fill hook (g_mem_host_fill) this reads.
void memory_map_host_region(memory_map_t *m, const char *name, uint8_t *host_ptr, uint32_t phys_base, uint32_t size,
                            bool writable) {
    (void)m; // the selected map: the one under construction
    (void)name; // regions are matched by physical window, not name
    memory_map_t *sel = g_installed_map;
    if (!sel || !host_ptr || size == 0)
        return;
    // A machine that installed a page-fill hook (the PowerPC families) fills
    // its own physical view at once
    if (g_mem_host_fill)
        host_fill_region(host_ptr, phys_base, size, writable);
    host_region_record(sel, host_ptr, phys_base, size, writable, false);
    if (g_mem_map_changed)
        g_mem_map_changed(); // fetch caches hold host pointers the SoA cannot evict
}

void memory_map_host_region_alias(memory_map_t *m, uint32_t alias_phys_base, uint32_t original_phys_base) {
    (void)m; // the selected map, as above
    memory_map_t *sel = g_installed_map;
    for (int i = 0; sel && i < sel->host_fill_count; i++) {
        const mem_host_fill_region_t r = sel->host_fill_regions[i];
        if (r.phys_base != original_phys_base)
            continue;
        if (g_mem_host_fill) {
            // Machine-owned physical view: the alias is a second page fill of
            // the same host bytes.  Card register windows are registered
            // AFTER their aliases (display_card_24ac.c), so a device page
            // still wins its page.
            host_fill_region(r.host, alias_phys_base, r.size, r.writable);
            return;
        }
        host_region_record(sel, r.host, alias_phys_base, r.size, r.writable, true);
        return;
    }
    LOG(1, "memory_map_host_region_alias: no host region at phys $%08X; alias $%08X dropped", original_phys_base,
        alias_phys_base);
}

void memory_map_host_regions_fill(memory_map_t *m, void (*fill)(uint32_t page_index, uint8_t *host_ptr, bool writable),
                                  uint32_t mode24_ram_top) {
    if (!m || !fill)
        return;
    for (int i = 0; i < m->host_fill_count; i++) {
        const mem_host_fill_region_t *r = &m->host_fill_regions[i];
        uint32_t pages = r->size >> MEM_PAGE_SHIFT;
        uint32_t start = r->phys_base >> MEM_PAGE_SHIFT;
        if (r->alias) {
            // A page a device window decodes keeps it (the 8•24 GC's
            // command-block window over its frame-buffer alias): an alias is
            // filled only where no device is
            for (uint32_t p = 0; p < pages && start + p < g_page_count; p++)
                if (!memory_phys_page(start + p)->dev)
                    fill(start + p, r->host + (p << MEM_PAGE_SHIFT), r->writable);
            continue;
        }
        for (uint32_t p = 0; p < pages && start + p < g_page_count; p++)
            fill(start + p, r->host + (p << MEM_PAGE_SHIFT), r->writable);
        // Mode-24 (24-bit Memory Manager) slot window: slot s ($9..$E) has a
        // 1 MB region at $00s00000 mirroring the start of its 32-bit slot
        // space at $Fs000000 (GLUE/BBU decode both to the same slot).
        if (!mode24_ram_top || !r->writable)
            continue;
        uint32_t slot_nibble = r->phys_base >> 28; // $F for slot space
        int slot = (int)((r->phys_base >> 24) & 0xFu);
        if (slot_nibble != 0xFu || slot < 0x9 || slot > 0xE)
            continue;
        uint32_t alias_bytes = 0x100000u; // 1 MB Mode-24 slot window
        if (alias_bytes > r->size)
            alias_bytes = r->size;
        uint32_t alias_pages = alias_bytes >> MEM_PAGE_SHIFT;
        uint32_t start24 = ((uint32_t)slot << 20) >> MEM_PAGE_SHIFT; // $00s00000
        // Installed RAM wins.  The window only exists where nothing else
        // decodes: with more than 9 MB in the low bank, $00s00000 is RAM to the
        // memory controller, which is how 32-bit Mac OS, A/UX and Linux use it.
        // (24-bit mode addresses 8 MB of RAM at most, so the window it needs is
        // never under RAM.)  Laid over RAM, it handed a 16 MB IIci's
        // $00C00000-$00CFFFFF to a display card in slot $C: Linux put process
        // stacks there and they filled with the desktop pattern.
        uint32_t ram_pages = mode24_ram_top >> MEM_PAGE_SHIFT;
        for (uint32_t p = 0; p < alias_pages && start24 + p < g_page_count; p++)
            if (start24 + p >= ram_pages)
                fill(start24 + p, r->host + (p << MEM_PAGE_SHIFT), true);
    }
}

// ============================================================================

// Allocate and initialise a memory map for the given address space and RAM/ROM sizes.
// The page table is allocated dynamically based on address_bits.
// Machine-specific memory layout (page table population) is done by the machine's
// memory_layout_init callback, not here.
memory_map_t *memory_map_init(int address_bits, uint32_t ram_size, uint32_t rom_size, memory_bus_err_window_t bus_err,
                              const rom_image_t *rom) {
    // Validate address_bits before deciding the page-table shape so a 28 or 0
    // doesn't silently default to the 24-bit layout.
    GS_ASSERTF(address_bits == 24 || address_bits == 32, "memory_map_init: address_bits must be 24 or 32 (got %d)",
               address_bits);
    memory_map_t *mem = (memory_map_t *)calloc(1, sizeof(memory_map_t));
    GS_ASSERTF(mem != NULL, "memory_map_init: out of memory allocating memory_map_t");

    // Store parameterised sizes for later use by layout, checkpoint, and cmd_rom
    mem->ram_size = ram_size;
    mem->rom_size = rom_size;

    // The board's bus-error window (the slow path's alias while selected).
    mem->bus_err = bus_err;

    // The layout fills (memory_populate_pages, memory_populate_ram_mirror and
    // the machines' own page fills) write SoA entries before anything
    // tracks them, so the tracker starts overflowed: the first real
    // invalidation zeroes the whole arrays, and the list is exact from then
    // on.  On a machine whose MMU never invalidates (no PMMU) it simply
    // stays that way, unused.
    mem->track_overflow = true;
    mem->dev_gen = 1; // a descriptor's gen 0 is never current

    // Allocate the flat RAM+ROM image (ram_size + rom_size bytes)
    size_t image_size = (size_t)ram_size + (size_t)rom_size;
    mem->image = calloc(1, image_size);
    GS_ASSERTF(mem->image != NULL, "memory_map_init: out of memory allocating %zu-byte image", image_size);

    // Allocate page table sized for the given address space
    if (address_bits == 32) {
        mem->address_mask = 0xFFFFFFFFUL; // full 32-bit
        mem->page_count = 1 << (32 - MEM_PAGE_SHIFT); // 1,048,576 pages
    } else {
        // 24-bit (Macintosh Plus / SE)
        mem->address_mask = 0x00FFFFFFUL;
        mem->page_count = 1 << (24 - MEM_PAGE_SHIFT); // 4,096 pages
    }
    mem->cpu_address_mask = mem->address_mask; // the CPU decodes the whole space
    size_t pages = (size_t)mem->page_count;

    // AoS cold-path page table (device dispatch)
    mem->page_table = (page_entry_t *)calloc(pages, sizeof(page_entry_t));
    assert(mem->page_table != NULL && "failed to allocate page table");

    // SoA fast-path arrays (calloc → zero = slow path for all pages initially)
    mem->supervisor_read = (uintptr_t *)calloc(pages, sizeof(uintptr_t));
    mem->supervisor_write = (uintptr_t *)calloc(pages, sizeof(uintptr_t));
    mem->user_read = (uintptr_t *)calloc(pages, sizeof(uintptr_t));
    mem->user_write = (uintptr_t *)calloc(pages, sizeof(uintptr_t));
    assert(mem->supervisor_read && mem->supervisor_write && mem->user_read && mem->user_write);

    // Memory logpoint reference-count array (zero = no logpoint on that page),
    // and the physical-page one, sized the same way so any physical page the
    // guest can reach is coverable.
    mem->logpoint_page_count = (uint16_t *)calloc(pages, sizeof(uint16_t));
    mem->logpoint_phys_page_count = (uint16_t *)calloc(pages, sizeof(uint16_t));
    assert(mem->logpoint_page_count && mem->logpoint_phys_page_count);

    // Write-entry occupancy per 256-page chunk (code-page reverse scan).
    mem->soa_chunk = (uint8_t *)calloc((pages + 255) / 256, sizeof(uint8_t));
    assert(mem->soa_chunk);
    // The machine under construction builds into its own map: select it.
    // Selection also makes its image code region 0 (memory_map_select).
    memory_map_select(mem);

    // The ROM is on the board from power-on: the region is created filled.
    if (rom && rom->data && rom->size) {
        memcpy(mem->image + ram_size, rom->data, rom->size < rom_size ? rom->size : rom_size);
        if (rom->path)
            mem->rom_filename = strdup(rom->path);
    }

    // Object-tree binding — instance_data is the memory_map_t itself,
    // memory.peek's accessors call into the global memory_read_* helpers
    // directly so its instance_data is unused.
    mem->memory_object = memory_object_new(mem, &mem->peek_object, &mem->poke_object);

    return mem;
}

// Load a saved map over one as built: RAM.  The ROM is a construction
// argument on a restore too -- the description names it and the restore
// resolved its bytes (system_checkpoint_load) -- so it is not part of the state.
void memory_map_load(memory_map_t *mem, checkpoint_t *checkpoint) {
    system_read_checkpoint_data(checkpoint, mem->image, mem->ram_size, "ram");
}

// ============================================================================
// Lifecycle: Destructor
// ============================================================================

// Free resources associated with a memory map instance
void memory_map_delete(memory_map_t *mem) {
    if (!mem)
        return;
    free(mem->claims);
    free(mem->unres_chunk);
    while (mem->host_windows) {
        struct host_window *next = mem->host_windows->next;
        free(mem->host_windows);
        mem->host_windows = next;
    }
    mem->claims = NULL;
    mem->unres_chunk = NULL;
    memory_object_delete(mem->memory_object, mem->peek_object, mem->poke_object);
    mem->memory_object = mem->peek_object = mem->poke_object = NULL;
    // Free mappings
    mapping_t *m = mem->map;
    while (m) {
        mapping_t *next = m->next;
        if (m->name)
            free(m->name);
        free(m);
        m = next;
    }
    // Deselect it if it is the selected map, then free what it owns.
    if (g_installed_map == mem)
        memory_map_select(NULL);
    free(mem->page_table);
    free(mem->track_page);
    free(mem->supervisor_read);
    free(mem->supervisor_write);
    free(mem->user_read);
    free(mem->user_write);
    free(mem->logpoint_page_count);
    free(mem->logpoint_phys_page_count);
    free(mem->soa_chunk);
    free(mem->write_refused);
    free(mem->refused_pages);
    dev_entries_free(mem);
    // Free RAM/ROM image buffer
    if (mem->image) {
        free(mem->image);
        mem->image = NULL;
    }
    // Free ROM filename if present
    if (mem->rom_filename) {
        free(mem->rom_filename);
        mem->rom_filename = NULL;
    }
    free(mem);
}

// ============================================================================
// Lifecycle: Checkpointing
// ============================================================================

// Save memory state to a checkpoint
void memory_map_checkpoint(memory_map_t *restrict mem, checkpoint_t *checkpoint) {
    if (!mem || !checkpoint)
        return;

    // RAM only: the ROM's bytes travel with the description (system.c)
    system_write_checkpoint_data(checkpoint, mem->image, mem->ram_size, "ram");
}

// ============================================================================
// Operations
// ============================================================================

// Print the current memory map to stdout
void memory_map_print(memory_map_t *restrict mem) {
    mapping_t *map = mem->map;

    while (map != NULL) {

        out_printf("0x%08x - 0x%08x: %s\n", map->addr, map->addr + map->size - 1, map->name);
        map = map->next;
    }
}

// The node in the machine's tree (see the header).
struct object *memory_map_object(memory_map_t *mem) {
    return mem ? mem->memory_object : NULL;
}

// === The decode dump ==========================================================
//
// What every physical page of the selected map decodes to, as text a build can
// compare with another's: runs of pages that decode alike, each named by what
// backs it rather than by host addresses.  RAM and ROM by their offset in the
// map's image; other host memory (card VRAM, declaration ROMs) by the order its
// buffers are first met, walking up the address space; devices likewise, by
// their handlers and context, with the offset the handler sees.  Resolving a
// page is pure (it fills the page table, a cache), so a dump changes nothing a
// guest can see.

#define DUMP_MAX_IDS 512

typedef struct dump_buf {
    const uint8_t *base;
    size_t len;
} dump_buf_t;

typedef struct dump_dev {
    const void *r8, *r32, *w32;
    const void *ctx;
} dump_dev_t;

typedef struct dump_state {
    const memory_map_t *m;
    dump_buf_t bufs[DUMP_MAX_IDS];
    int n_bufs;
    dump_dev_t devs[DUMP_MAX_IDS];
    int n_devs;
} dump_state_t;

// A host page's name: "ram+off", "rom+off", or "hostN+off"
static void dump_host_name(dump_state_t *s, const uint8_t *p, char *out, size_t n) {
    const memory_map_t *m = s->m;
    if (!p) {
        snprintf(out, n, "-");
        return;
    }
    if (p >= m->image && p < m->image + m->ram_size) {
        snprintf(out, n, "ram+%X", (unsigned)(p - m->image));
        return;
    }
    if (p >= m->image + m->ram_size && p < m->image + m->ram_size + m->rom_size) {
        snprintf(out, n, "rom+%X", (unsigned)(p - m->image - m->ram_size));
        return;
    }
    for (int i = 0; i < s->n_bufs; i++) {
        dump_buf_t *b = &s->bufs[i];
        if (p >= b->base && p < b->base + b->len) {
            snprintf(out, n, "host%d+%X", i, (unsigned)(p - b->base));
            return;
        }
        if (p == b->base + b->len) { // the buffer continues
            b->len += MEM_PAGE_SIZE;
            snprintf(out, n, "host%d+%X", i, (unsigned)(p - b->base));
            return;
        }
    }
    if (s->n_bufs < DUMP_MAX_IDS) {
        s->bufs[s->n_bufs] = (dump_buf_t){.base = p, .len = MEM_PAGE_SIZE};
        snprintf(out, n, "host%d+0", s->n_bufs++);
        return;
    }
    snprintf(out, n, "host?");
}

// A device's id: the order its handlers and context are first met
static int dump_dev_id(dump_state_t *s, const page_entry_t *pe) {
    dump_dev_t d = {.r8 = (const void *)pe->dev->read_uint8,
                    .r32 = (const void *)pe->dev->read_uint32,
                    .w32 = (const void *)pe->dev->write_uint32,
                    .ctx = pe->dev_context};
    for (int i = 0; i < s->n_devs; i++)
        if (!memcmp(&s->devs[i], &d, sizeof d))
            return i;
    if (s->n_devs < DUMP_MAX_IDS) {
        s->devs[s->n_devs] = d;
        return s->n_devs++;
    }
    return -1;
}

// One page's description, with `delta` the part that advances a page per page
// (so a run is pages whose descriptions match once the delta is taken out)
typedef struct dump_page {
    char what[112]; // kind and identity
    int64_t off_rd, off_wr; // offsets that advance by a page along a run
    bool has_rd, has_wr; // which of them a side has
} dump_page_t;

static void dump_describe(dump_state_t *s, uint32_t page, dump_page_t *d) {
    const page_entry_t *pe = memory_phys_page(page);
    uint32_t addr = page << MEM_PAGE_SHIFT;
    d->off_rd = d->off_wr = 0;
    d->has_rd = d->has_wr = false;
    if (!pe || (!pe->host_rd && !pe->host_wr && !pe->dev)) {
        bool berr = addr >= s->m->bus_err.lo && addr <= s->m->bus_err.hi;
        snprintf(d->what, sizeof d->what, "empty%s", berr ? " berr" : "");
        return;
    }
    if (pe->dev) {
        int id = dump_dev_id(s, pe);
        snprintf(d->what, sizeof d->what, "dev%d", id);
        d->off_rd = d->off_wr = (int64_t)addr - (int64_t)pe->base_addr;
        d->has_rd = d->has_wr = true;
        return;
    }
    char rd[48], wr[48];
    dump_host_name(s, pe->host_rd, rd, sizeof rd);
    dump_host_name(s, pe->host_wr, wr, sizeof wr);
    // The names carry the offset: split the "+off" off so a run can advance it
    char *prd = strchr(rd, '+'), *pwr = strchr(wr, '+');
    d->has_rd = prd != NULL;
    d->has_wr = pwr != NULL;
    if (prd) {
        d->off_rd = (int64_t)strtoull(prd + 1, NULL, 16);
        *prd = 0;
    }
    if (pwr) {
        d->off_wr = (int64_t)strtoull(pwr + 1, NULL, 16);
        *pwr = 0;
    }
    const char *kind = pe->host_wr == pe->host_rd ? "rw" : (pe->host_wr ? "split" : "ro");
    snprintf(d->what, sizeof d->what, "%s %s %s", kind, rd, wr);
}

// One run, pages [first, end)
static void dump_run(FILE *f, const dump_page_t *run, uint32_t first, uint32_t end) {
    fprintf(f, "%08X-%08X %s", first << MEM_PAGE_SHIFT, (uint32_t)(((uint64_t)end << MEM_PAGE_SHIFT) - 1), run->what);
    if (!strncmp(run->what, "dev", 3))
        fprintf(f, " @%llX", (unsigned long long)run->off_rd);
    else if (strncmp(run->what, "empty", 5))
        fprintf(f, " @%llX/%llX", (unsigned long long)run->off_rd, (unsigned long long)run->off_wr);
    fputc('\n', f);
}

void memory_decode_dump(memory_map_t *m, FILE *f) {
    if (!m || !f || g_installed_map != m)
        return;
    dump_state_t *s = calloc(1, sizeof *s);
    if (!s)
        return;
    s->m = m;
    fprintf(f, "# decode dump: span $%08X cpu-mask $%08X berr $%08X-$%08X ram $%X rom $%X\n", m->address_mask,
            m->cpu_address_mask, m->bus_err.lo, m->bus_err.hi, m->ram_size, m->rom_size);
    uint32_t pages = (uint32_t)m->page_count;
    dump_page_t run = {0}, cur;
    uint32_t run_start = 0;
    for (uint32_t p = 0; p < pages; p++) {
        dump_describe(s, p, &cur);
        int64_t step = (int64_t)(p - run_start) * MEM_PAGE_SIZE;
        if (p > 0 && !strcmp(cur.what, run.what) && cur.off_rd == run.off_rd + (cur.has_rd ? step : 0) &&
            cur.off_wr == run.off_wr + (cur.has_wr ? step : 0))
            continue;
        if (p > 0)
            dump_run(f, &run, run_start, p);
        run = cur;
        run_start = p;
    }
    dump_run(f, &run, run_start, pages);
    free(s);
}
