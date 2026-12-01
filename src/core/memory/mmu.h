// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// mmu.h
// 68030 PMMU / MC68851 (Paged Memory Management Unit) interface.
// Implements lazy-fill TLB using SoA pointer arrays in memory.h.
// Table walks resolve guest translation descriptors to physical addresses.

#ifndef MMU_H
#define MMU_H

#include "memory.h" // g_active_read/g_active_write/g_page_count for the shared fault epilogue
#include "mmu_trace.h" // mmu_xlate_t / mmu_trace_t for the debugger's translation

#include <stdbool.h>
#include <stdint.h>

// Forward declarations (memory.h has the page_entry definition; mmu040.h
// has the 68040 MMU register file)
typedef struct page_entry page_entry_t;
struct mmu040_state;

// === TC Register field extraction ===
#define TC_ENABLE(tc) ((tc) >> 31)
#define TC_SRE(tc)    (((tc) >> 25) & 1)
#define TC_FCL(tc)    (((tc) >> 24) & 1)
#define TC_PS(tc)     (((tc) >> 20) & 0xF)
#define TC_IS(tc)     (((tc) >> 16) & 0xF)
#define TC_TIA(tc)    (((tc) >> 12) & 0xF)
#define TC_TIB(tc)    (((tc) >> 8) & 0xF)
#define TC_TIC(tc)    (((tc) >> 4) & 0xF)
#define TC_TID(tc)    ((tc) & 0xF)

// === Descriptor type codes ===
#define DESC_DT_INVALID 0 // invalid descriptor
#define DESC_DT_PAGE    1 // page descriptor (early termination OK)
#define DESC_DT_TABLE4  2 // valid 4-byte (short) table descriptor
#define DESC_DT_TABLE8  3 // valid 8-byte (long) table descriptor

// === TT Register field extraction ===
#define TT_ENABLE(tt)  (((tt) >> 15) & 1)
#define TT_BASE(tt)    (((tt) >> 24) & 0xFF)
#define TT_MASK(tt)    (((tt) >> 16) & 0xFF)
#define TT_RW(tt)      (((tt) >> 13) & 1) // 0=match both, 1=match R/W field
#define TT_RWM(tt)     (((tt) >> 12) & 1) // 0=match writes, 1=match reads
#define TT_CI(tt)      (((tt) >> 10) & 1) // cache inhibit
#define TT_FC_BASE(tt) (((tt) >> 4) & 7) // function code base
#define TT_FC_MASK(tt) ((tt) & 7) // function code mask

// === MMUSR (MC68030 PMMU status register) bit positions ===
// Must match the hardware layout exactly: A/UX reads MMUSR after PTEST and
// masks specific bits.  e.g. realvtop ($5A596) tests `MMUSR & $E400` =
// {B(15), L(14), S(13), I(10)} to decide a translation failed; if I sits at
// the wrong bit, an invalid page reads back as a valid translation to whatever
// the (zero) descriptor encodes — physical 0 — and the kernel writes user data
// onto the vector table.  Likewise W must be bit 11 (NOT in the $E400 mask) so
// a write-protected page doesn't spuriously read as a failed translation.
#define MMUSR_B       (1u << 15) // bus error during walk
#define MMUSR_L       (1u << 14) // limit violation
#define MMUSR_S       (1u << 13) // supervisor-only page
#define MMUSR_W       (1u << 11) // write-protected
#define MMUSR_I       (1u << 10) // invalid descriptor
#define MMUSR_T       (1u << 6) // transparent translation
#define MMUSR_M       (1u << 4) // modified
#define MMUSR_N_SHIFT 0 // number of levels traversed (bits 2:0)

// One host-backed physical region on the bus map (card VRAM, a declaration
// ROM, built-in video, or an alias of one of those).  Kept in a small list
// in mmu_state_t; resolved by phys_to_host in registration order.
#define MMU_HOST_REGION_MAX 16
typedef struct mmu_host_region {
    uint8_t *host; // host base pointer (NULL = unused entry)
    uint32_t phys_base; // guest-physical base address
    uint32_t size; // region size in bytes
    bool writable; // false = read-only (declaration ROMs)
    bool alias; // registered via memory_map_host_region_alias: resolver-only —
                // never projected into the page table (a device window may
                // deliberately overlap the alias range and must keep its pages,
                // e.g. the 8•24 GC's command-block window over its FB alias)
} mmu_host_region_t;

// Which paged MMU a mmu_state_t models (MC68030UM section 9; MC68851UM).
// The register file, table walker, ATC model and SoA fill are one, shared:
// the 68030's PMMU is, for translation, a subset of the MC68851.  The model
// decides only the extras: the 851 adds DRP, PCSR, CAL/VAL/SCC/AC and the
// breakpoint registers, reports PTEST results in its PSR layout and has no
// transparent-translation registers.  MMU_PMMU_ABSENT is a bus map with no
// translation unit behind it -- a 68020 whose PMMU socket is empty (or holds
// board logic such as the Macintosh II's AMU): the CPU's coprocessor ID 0
// then finds nothing, and nothing ever enables translation.
typedef enum mmu_pmmu_model {
    MMU_PMMU_68030 = 0, // the 68030's on-chip PMMU (the zero value: every existing board)
    MMU_PMMU_68851, // an MC68851 on a 68020's coprocessor interface
    MMU_PMMU_ABSENT, // no paged MMU: the state is only the physical bus map
} mmu_pmmu_model_t;

// MC68851 extras (MC68851UM 6.1): the PSR bits the 68030's MMUSR lacks, and
// the PCSR, AC and BACx fields the model acts on.
#define PSR851_A        (1u << 12) // access-level violation
#define PSR851_M        (1u << 9) // modified
#define PSR851_G        (1u << 8) // gate
#define PSR851_C        (1u << 7) // globally shared
#define PCSR851_F       (1u << 15) // the last CRP load flushed the task's ATC entries
#define PCSR851_LW      (1u << 14) // lock warning
#define AC851_MC        (1u << 7) // module control
#define AC851_ALC_MASK  (3u << 4) // access-level control
#define AC851_MDS_MASK  3u // module descriptor size
#define AC851_WRITABLE  (AC851_MC | AC851_ALC_MASK | AC851_MDS_MASK)
#define BAC851_BPE      (1u << 15) // breakpoint enable
#define BAC851_WRITABLE (BAC851_BPE | 0xFFu) // BPE and the skip count
#define RPT851_ENTRIES  8 // the root pointer table: one CRP per task alias

// Result of a table walk
typedef struct mmu_walk_result {
    uint32_t physical_addr; // resolved physical page address
    uint32_t page_size_bits; // log2 of effective page size (e.g. 12 = 4KB, 25 = 32MB); on a failed
                             // walk, log2 of the range the failing descriptor covers
    uint32_t descriptor_addr; // physical address of the last descriptor examined (for PTEST's A-reg output)
    bool valid; // true if walk succeeded
    bool supervisor_only; // S bit from descriptor
    bool write_protected; // W bit from descriptor
    bool modified; // M bit from descriptor
    bool gate; // G bit of the page descriptor (MC68851 only: the 68030 ignores it)
    bool shared; // SG in the root pointer or any long descriptor of the search (MC68851 only)
    uint16_t mmusr; // MMUSR bits for PTEST
} mmu_walk_result_t;

// MMU state for 68030 — registers set via PMOVE instructions
// One cached early-termination block descriptor (mmu.c's ATC model).
typedef struct atc_block {
    uint32_t log_base; // logical range base (aligned to coverage)
    uint32_t log_mask; // ~(coverage-1)
    uint32_t phys_base; // physical range base (same alignment)
    bool supervisor_only; // S bit from the walked descriptor
    bool write_protected; // W bit from the walked descriptor
    bool modified; // M bit from the walked descriptor (write-fill gate)
    bool fc_super; // FC class of the walk (matters when TC.SRE=1)
    bool valid; // entry live?
} atc_block_t;
#define ATC_BLOCKS 16 // small, round-robin; the real 68030 ATC holds 22 entries

typedef struct mmu_state {
    // 68030 MMU registers (set via PMOVE)
    uint64_t crp; // CPU root pointer (64-bit descriptor)
    uint64_t srp; // Supervisor root pointer
    uint32_t tc; // Translation control
    uint32_t tt0; // Transparent translation register 0
    uint32_t tt1; // Transparent translation register 1
    // The TT1 value the board holds from power-on, which every CPU reset
    // restores (0: none -- a reset clears TT1.E as the 68030 does).  The II
    // boards use it for a supervisor-only identity map of NuBus $F0..$FF that
    // their slot space depends on (glue.c); a construction fact of the
    // board, not guest state, so it is not checkpointed.
    uint32_t tt1_board;
    uint16_t mmusr; // MMU status register

    bool enabled; // TC.E bit — is translation active?
    bool tlb_was_enabled; // last value of `enabled` seen by mmu_invalidate_tlb;
                          // the invalidation can shortcut-return when both
                          // current and previous calls find MMU off, since
                          // PMOVE updates to TC/SRP/TT0/TT1 don't perturb
                          // the direct-host SoA mappings under MMU-disabled.

    // Host-side state for table walks
    uint8_t *physical_ram; // base of physical RAM buffer
    uint32_t physical_ram_size; // size of installed RAM in bytes (total, or Bank A in two-bank mode)
    uint32_t ram_size_max; // max RAM the controller supports (e.g. 128MB on SE/30)

    // Optional second physical RAM bank (Macintosh IIsi: Bank A soldered at
    // physical 0 holding the video frame buffer at its bottom; Bank B SIMM
    // expansion at physical $04000000 which the OS makes system "low memory").
    // When ram_b_size==0 (all other machines) RAM is a single contiguous bank
    // and the resolvers use the simple `phys < physical_ram_size` path.  When
    // set, RAM is two discontiguous banks, each mirroring within a 64 MB window
    // (the boot ROM sizes each bank by that wrap).
    uint8_t *physical_ram_b; // host base of Bank B (NULL = single-bank machine)
    uint32_t ram_a_size; // Bank A size in bytes (mirror modulus for [0, ram_b_phys_base))
    uint32_t ram_b_phys_base; // physical address where Bank B begins ($04000000)
    uint32_t ram_b_size; // Bank B size in bytes (mirror modulus); 0 = single-bank
    uint32_t ram_b_window; // size of Bank B's mirror window ($04000000 = 64 MB)
    uint8_t *physical_rom; // base of physical ROM buffer
    uint32_t physical_rom_size; // size of ROM in bytes
    uint32_t rom_phys_base; // physical address where ROM region starts
    uint32_t rom_region_end; // end of ROM mirror region (exclusive)

    // Host-backed physical regions beyond RAM/ROM (card VRAM, declaration
    // ROMs, built-in video buffers, and their aliases).  Formerly a single
    // VRAM + single VROM slot pair — a list since the Quadra work, where a
    // machine carries built-in DAFB VRAM *and* NuBus card regions at once.
    // Registered through memory_map_host_region()/_alias(); resolved in
    // registration order by phys_to_host/phys_is_writable.
    mmu_host_region_t host_regions[MMU_HOST_REGION_MAX];
    int host_region_count; // populated entries in host_regions[]

    // NuBus bus error range: only unmapped reads in this physical address
    // range generate bus errors.  Outside this range, unmapped TT-mapped
    // reads return 0 silently (as the hardware does for non-NuBus slots).

    // 68040 front-end: when non-NULL, this machine's
    // translation front-end (TTR match + fixed three-level walk in mmu040.c)
    // replaces the PMMU one; the physical resolver, SoA fill, and TLB
    // tracking above are shared.  `enabled` mirrors the 040 TC.E bit so the
    // memory.c fast-path checks stay unchanged.  Set via mmu_attach_mmu040.
    struct mmu040_state *m040;

    // The block-descriptor cache (the model of the 68030's ATC) and its
    // round-robin cursor.  The machine's own, so building another machine
    // cannot flush it.
    atc_block_t atc[ATC_BLOCKS];
    int atc_next;

    // Last CRP observed while the CPU was in user mode.  Snapshotted by the
    // supervisor→user transition in cpu_internal.h's set_sr path.  A/UX swaps
    // CRP per process, so this value pins the user process that was most
    // recently on the CPU — used by `set-mouse --aux` to translate MAE
    // Toolbox globals (MTemp/RawMouse/Mouse) into MAE's address space even
    // when the CPU is currently in supervisor mode.  0 if no user-mode entry
    // has been observed yet.
    uint64_t last_user_crp;

    // The instruction cache across a translation switch.  The 68030's
    // on-chip instruction cache is logically addressed, so code that warms it
    // and then turns translation on keeps executing the cached lines even
    // where the new tables map nothing (the V8-family ROMs run their
    // MMU-enable sequence twice from the 24-bit ROM window, then PMOVE TC and
    // JMP to the 32-bit ROM space).  There is no instruction-cache model, so
    // PMOVE to TC with the cache enabled holds the page the PC is in under its
    // OLD translation: the next miss on that logical page refills from it
    // (read-only) once, and the next ATC invalidation drops the hold.  Page
    // granular, where the cache is 16-byte lines: an approximation that only
    // ever serves bytes the instruction stream was already reading.  Only a
    // board that sets `icache_hold_enabled` gets it, and only the fetch of
    // the instruction after the PMOVE takes it: the first TLB miss of any
    // other kind drops the hold unused.
    bool icache_hold_enabled; // the board's ROM depends on the hold (the V8 family)
    uint32_t icache_hold_pc; // the instruction the PMOVE was followed by
    uint32_t icache_hold_log; // logical page of the held code
    uint32_t icache_hold_phys; // its physical page under the old translation
    uint8_t icache_hold; // 0 none, 1 armed, 2 armed past the PMOVE's own flush

    // Which MMU this is (mmu_pmmu_model_t; 0, the 68030, for every board that
    // does not say).  A construction fact the board sets once, before any
    // guest code runs -- not guest state, so not checkpointed.
    uint8_t pmmu_model;

    // MC68851 registers (MC68851UM 6.1), zero and unused on the 68030.  The
    // PSR is `mmusr` above: the two are the same register in two layouts.
    uint64_t drp; // DMA root pointer (FC3 = 1 masters; the CPU never uses it)
    uint16_t pcsr; // PMMU cache status: F, LW and the current task alias
    uint16_t ac; // access control: MC, ALC, MDS
    uint8_t cal; // current access level (bits 7:5)
    uint8_t val; // validate access level (bits 7:5)
    uint8_t scc; // stack change control
    uint16_t bad[8]; // breakpoint acknowledge data
    uint16_t bac[8]; // breakpoint acknowledge control: BPE and the skip count
    // The root pointer table (MC68851UM 5.3): recently loaded CRP values, one
    // per task alias, and the round-robin cursor that stands in for its
    // pseudo-LRU replacement.  Only PCSR shows it to the guest.
    uint64_t rpt[RPT851_ENTRIES];
    uint8_t rpt_valid; // bit n: rpt[n] holds a CRP
    uint8_t rpt_next; // replacement cursor
} mmu_state_t;

// True when this state models an MC68851 (the 68020's coprocessor PMMU).
static inline bool mmu_is_68851(const mmu_state_t *mmu) {
    return mmu && mmu->pmmu_model == MMU_PMMU_68851;
}

// === Lifecycle ===

// Create MMU state with pointers to physical RAM/ROM.
// ram_size_max is the maximum RAM the memory controller supports (bus error above this).
// rom_region_end marks the end of the address range where ROM mirrors repeat.
mmu_state_t *mmu_init(uint8_t *physical_ram, uint32_t ram_size, uint32_t ram_size_max, uint8_t *physical_rom,
                      uint32_t rom_size, uint32_t rom_phys_base, uint32_t rom_region_end);

// Destroy MMU state
void mmu_delete(mmu_state_t *mmu);

// Arm the instruction-cache hold for the page holding `pc`, translated with
// the CURRENT state (call before the new TC takes effect).  See icache_hold_*.
void mmu_icache_hold(mmu_state_t *mmu, uint32_t pc, bool supervisor);

// === TLB Management ===

// Invalidate the entire software TLB (zero all four SoA arrays).
// Called on PMOVE to TC/CRP/SRP and PFLUSHA.
void mmu_invalidate_tlb(mmu_state_t *mmu);

// The population tracker the invalidation above uses (tlb_track_page,
// memory_soa_invalidate) belongs to the memory map, which owns the SoA arrays
// it describes: see memory.h.

// === Address Translation ===

// Handle a TLB miss: perform table walk (or TT check), fill SoA entry.
// Returns true if translation succeeded (SoA entry populated, retry access).
// Returns false if translation failed (invalid descriptor → caller raises bus error).
bool mmu_handle_fault(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor);

// PLOAD instruction: like mmu_handle_fault, but always performs a fresh table
// walk, bypassing the block-descriptor cache (PLOAD's purpose is to reload
// the ATC from the current guest tables).
bool mmu_pload(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor);

// Test address translation without faulting (PTEST instruction).
// Performs table walk and returns MMUSR value.
// If desc_addr_out is non-NULL, also returns the physical address of the last
// descriptor examined (what PTEST's optional A-reg output requires).
uint16_t mmu_test_address(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor,
                          uint32_t *desc_addr_out);

// PTEST with its level field: level 0 searches the ATC (TT0/TT1 apply), levels
// 1-7 search the tables to at most that many descriptors and ignore TT0/TT1
// (MC68030UM Table 9-3).  mmu_test_address is the level-0 form.
uint16_t mmu_ptest(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor, unsigned level,
                   uint32_t *desc_addr_out);

// Check transparent translation registers (TT0/TT1).
// Returns true if address matches a TT register (bypass table walk).
bool mmu_check_tt(mmu_state_t *mmu, uint32_t addr, bool write, bool supervisor);

// Debug-only translation: resolve logical address to physical without side effects.
// Returns the physical address, or logical_addr if translation fails.
uint32_t mmu_translate_debug(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor);

// Like mmu_translate_debug but reports whether the walk yielded a VALID
// translation.  Side-effect-free (no SoA fill).  Writes the physical address
// (or logical_addr on failure / MMU-off / TT match) to *pa_out and returns
// true iff the address is genuinely translatable.  Callers need this to tell a
// real identity mapping (phys==logical, valid) apart from a FAILED walk (which
// mmu_translate_debug also reports as phys==logical) — the latter must fault,
// not be treated as identity.
bool mmu_translate_checked(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor, uint32_t *pa_out);

// The debugger's translation, shared by machine.cpu.mmu.translate, .walk and
// .map on both 68K MMU kinds (the 68040 dispatches to mmu040.c).
// Side-effect-free (no SoA fill, no U/M updates).  Fills *out; with a
// non-NULL `trace`, also records the TT check, the root pointer and each
// table level the walk read.  `fetch` puts the 68040's instruction TT
// registers ahead of its data ones; the 030 does not distinguish.
void mmu_debug_translate(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor, bool fetch, mmu_xlate_t *out,
                         mmu_trace_t *trace);

// Translate `logical_addr` against an arbitrary CRP root rather than the
// current `mmu->crp`.  Used by the test harness to reach a known
// user-process address space (e.g. MAE under A/UX) regardless of which
// process is currently scheduled.  Returns true on success and writes the
// physical address to `*pa_out`; false on translation failure or if
// `crp_root == 0`.  Side-effect-free: temporarily swaps and restores
// `mmu->crp` around the walk; SoA tables are not touched.
bool mmu_translate_with_crp(mmu_state_t *mmu, uint32_t logical_addr, uint64_t crp_root, uint32_t *pa_out);

// Physical memory read for debug commands (P: prefix).
// Bypasses MMU translation and reads directly from physical RAM/ROM/VRAM.
uint8_t mmu_read_physical_uint8(mmu_state_t *mmu, uint32_t phys_addr);
uint16_t mmu_read_physical_uint16(mmu_state_t *mmu, uint32_t phys_addr);
uint32_t mmu_read_physical_uint32(mmu_state_t *mmu, uint32_t phys_addr);

// Physical memory write for debug commands and harness code.  Bypasses the
// CPU SoA, so the write reliably hits the targeted PA regardless of which
// mode (user/supervisor) is currently active.  Returns true on success;
// false if the PA is unmapped or in a read-only region (ROM/VROM).
bool mmu_write_physical_uint8(mmu_state_t *mmu, uint32_t phys_addr, uint8_t value);
bool mmu_write_physical_uint16(mmu_state_t *mmu, uint32_t phys_addr, uint16_t value);
bool mmu_write_physical_uint32(mmu_state_t *mmu, uint32_t phys_addr, uint32_t value);

// Resolve a physical address to a host pointer, or NULL if not host-backed
// (RAM/ROM/VRAM/VROM only — I/O regions return NULL).  Used by the memory
// slow path when a physical-space logpoint suppressed the SoA fill.
uint8_t *mmu_phys_to_host(mmu_state_t *mmu, uint32_t phys_addr);
// True when the physical address is backed by writable host memory.
bool mmu_phys_is_writable(mmu_state_t *mmu, uint32_t phys_addr);

// Append a host-backed region to the bus map so table walks and TT matches
// can resolve it.  Registration order is resolution order; the list resets
// with each mmu_init.  Logs and drops the region when the list is full.
void mmu_register_host_region(mmu_state_t *mmu, uint8_t *host, uint32_t phys_base, uint32_t size, bool writable);

// Clone the registered host region that starts at `original_phys_base` at a
// second physical address (memory_map_host_region_alias on a 68k machine).
// The clone resolves in table walks but is never page-filled.  False when no
// region starts there.
bool mmu_register_host_region_alias(mmu_state_t *mmu, uint32_t alias_phys_base, uint32_t original_phys_base);

// Project every registered host region into the CPU page table by calling
// `fill(page, host_ptr, writable)` per 4 KiB page — machines run this after
// nubus_init so card VRAM/declaration ROMs are CPU-visible with the MMU off.
// `mode24_alias` additionally projects the first 1 MB of each *writable*
// slot-space region ($F9-$FE) at its Mode-24 window $00s00000 (the 24-bit
// Memory Manager slot alias the GLUE/OSS/MDU machines rely on; the 32-bit-
// clean MCU family passes false).
typedef void (*mmu_fill_page_fn)(uint32_t page_index, uint8_t *host_ptr, bool writable);
void mmu_host_regions_fill_pages(mmu_state_t *mmu, mmu_fill_page_fn fill, bool mode24_alias);

// Attach a 68040 register file (owned by the CPU) to this bus-side MMU
// state: translation dispatches to the mmu040.c walker from here on.
void mmu_attach_mmu040(mmu_state_t *mmu, struct mmu040_state *m040);

// Fill one 4 KiB SoA page from an already-resolved translation.  Exposed for
// the 68040 walker (mmu040.c); handles host resolution, logpoint suppression,
// and TLB tracking exactly like the PMMU fill.  `writable` gates the write
// arrays (further limited by host writability).
void mmu_fill_soa_page(mmu_state_t *mmu, uint32_t logical_page, uint32_t physical_page, bool fill_super, bool fill_user,
                       bool writable);

// Configure a second physical RAM bank (e.g. the Macintosh IIsi's SIMM Bank B
// at physical $04000000).  After this, Bank A is [0, ram_a_size) host-backed by
// `physical_ram` and mirroring within [0, bank_b_phys_base); Bank B is host-
// backed by `bank_b_host` and mirrors `bank_b_size` within
// [bank_b_phys_base, bank_b_phys_base + bank_b_window).  `physical_ram_size` is
// reset to ram_a_size so the single-bank paths never shadow Bank B.
void mmu_set_ram_bank_b(mmu_state_t *mmu, uint32_t ram_a_size, uint8_t *bank_b_host, uint32_t bank_b_phys_base,
                        uint32_t bank_b_size, uint32_t bank_b_window);

// Global MMU state pointer (set by machine init, NULL for 68000 machines)
extern struct mmu_state *g_mmu;

// Shared 68030/68040 fault epilogue.  After a fill attempt, a still-zero SoA
// entry means the physical page is a device window, unmapped, or logpointed.
// Only clearly-garbage physical addresses -- past the RAM controller's reach
// and below the ROM window -- bus-error; device windows dispatch in memory.c.
// The Mac ROM probes high addresses through page table entries and expects to
// read $FF without faulting, and the deferred bus error mechanism is
// incompatible with the ROM's bail-out handler for data probes.
//
// Returning false here is a BUS TIMEOUT, not a PMMU table-walk fault, so the
// stack frame must be the skip form ($A) rather than the retry form ($B).
// Both copies of this function used to return without touching
// g_bus_error_is_pmmu, leaving whatever the walk had set -- and the common
// writers set it true -- so an unmapped physical page reached through a valid
// descriptor produced a Format $B retry frame and the handler RTE'd straight
// back into the same access.  The 040's transparent-translation path already
// set the flag false explicitly for exactly this reason.
//
// The fill went to the SoA of the walk's function code (`supervisor`), so that
// is the array checked -- not the active pair, which differs from it for a
// PLOAD naming the other FC.
static inline bool mmu_fault_epilogue(struct mmu_state *bus, uint32_t emu_page, uint32_t phys_page, bool write,
                                      bool supervisor) {
    uint32_t page_index = emu_page >> MEM_PAGE_SHIFT;
    if (page_index < g_page_count) {
        uintptr_t *filled =
            write ? (supervisor ? g_supervisor_write : g_user_write) : (supervisor ? g_supervisor_read : g_user_read);
        if (filled && filled[page_index] == 0) {
            // Closer unmapped ranges (e.g. $006DB000 from corrupted page
            // tables) do not fault here; an instruction fetch from one reads
            // $FFFF, and f_trap (cpu_internal.h) turns that into a bus error.
            if (phys_page >= bus->ram_size_max && phys_page < bus->rom_phys_base) {
                // A write entry the code-page marks refused is backed memory,
                // not a hole (RAM above ram_size_max: the IIsi's bank B): the
                // slow path completes the store through the host page.
                uint8_t *host = write ? mmu_phys_to_host(bus, phys_page) : NULL;
                if (host && memory_host_is_code(host))
                    return true;
                g_bus_error_is_pmmu = false; // bus timeout: skip semantics
                return false;
            }
        }
    }
    return true;
}

#endif // MMU_H
