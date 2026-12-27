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
#include "object.h" // the inspector methods' types (member_t, arg_decl_t, value_t)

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
#define TT_ENABLE(tt) (((tt) >> 15) & 1)
#define TT_BASE(tt)   (((tt) >> 24) & 0xFF)
#define TT_MASK(tt)   (((tt) >> 16) & 0xFF)
// MC68030UM 9.7.3, Figure 9-37: bits 14-11 and 7 are reserved zero.
#define TT_RW(tt)      (((tt) >> 9) & 1) // R/W: 0 = writes transparent, 1 = reads
#define TT_RWM(tt)     (((tt) >> 8) & 1) // RWM: 1 = R/W ignored (both directions)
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
#define MMUSR_M       (1u << 9) // modified (the MC68851's PSR M position too)
#define MMUSR_N_SHIFT 0 // number of levels traversed (bits 2:0)

// Which paged MMU a mmu_state_t models (MC68030UM section 9; MC68851UM).
// The register file, table walker, ATC model and SoA fill are one, shared:
// the 68030's PMMU is, for translation, a subset of the MC68851.  The model
// decides only the extras: the 851 adds DRP, PCSR, CAL/VAL/SCC/AC and the
// breakpoint registers, reports PTEST results in its PSR layout and has no
// transparent-translation registers.  A 68020 whose PMMU socket is empty (or
// holds board logic such as the Macintosh II's AMU) has no MMU at all: the
// CPU's coprocessor ID 0 then finds nothing.
typedef enum mmu_pmmu_model {
    MMU_PMMU_68030 = 0, // the 68030's on-chip PMMU (the zero value)
    MMU_PMMU_68851, // an MC68851 on a 68020's coprocessor interface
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
    // restores (0: none -- a reset clears TT1.E as the 68030 does).  NOT
    // hardware: a reset clears TT1.E on every 68030 and no II-family ROM sets
    // TT1 (m68k_board.h, M68K_BOARD_TT1_NUBUS_SUPER, says why it is still
    // here).  A construction fact of the board (mmu_board_strap_t), not guest
    // state, so it is not checkpointed.
    uint32_t tt1_board;
    uint16_t mmusr; // MMU status register

    bool enabled; // TC.E bit — is translation active?
    bool tlb_was_enabled; // last value of `enabled` seen by mmu_invalidate_tlb;
                          // the invalidation can shortcut-return when both
                          // current and previous calls find MMU off, since
                          // PMOVE updates to TC/SRP/TT0/TT1 don't perturb
                          // the direct-host SoA mappings under MMU-disabled.

    // The physical range where a translated access with nothing behind it
    // times out -- past the memory controller's reach and below the ROM
    // window (mmu_fault_epilogue).  A construction fact of the board
    // (mmu_board_strap_t), not guest state.  The PMMU keeps no other view of
    // physical memory: its table walks and fills read the page table
    // (memory_phys_page, memory_phys_host).
    uint32_t fault_lo, fault_hi;

    // 68040 front-end: when non-NULL, this is the 68040's MMU (the CPU's, as
    // the PMMU is): its translation front-end (TTR match + fixed three-level
    // walk in mmu040.c) replaces the PMMU one; the SoA fill and TLB tracking
    // are shared.  `enabled` mirrors the 040 TC.E bit so the memory.c
    // fast-path checks stay unchanged.  Set via mmu_attach_mmu040.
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

    // Which MMU this is (mmu_pmmu_model_t; 0, the 68030).  A construction
    // fact of the CPU's -- not guest state, so not checkpointed.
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

// Create an MMU in its power-on state (translation off, no board strap).
mmu_state_t *mmu_init(void);

// Destroy MMU state
void mmu_delete(mmu_state_t *mmu);

// What the board straps the CPU's MMU with: construction facts, not guest
// state, so not checkpointed.
typedef struct mmu_board_strap {
    // TT1 from power-on, which every CPU reset restores (0: none).  A 68030's
    // only: an MC68851 has no transparent-translation registers.
    uint32_t tt1;
    // [fault_lo, fault_hi): a translated access with nothing behind it there
    // times out (mmu_fault_epilogue); elsewhere it floats.
    uint32_t fault_lo, fault_hi;
    // The board's ROM depends on the instruction-cache hold across a PMOVE
    // to TC (the V8 family; see icache_hold_*).
    bool icache_hold;
} mmu_board_strap_t;
void mmu_set_board_strap(mmu_state_t *mmu, const mmu_board_strap_t *strap);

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
// `crp_root == 0`.  Side-effect-free: the walk starts from `crp_root`,
// leaving `mmu->crp` untouched; SoA tables are not touched.
bool mmu_translate_with_crp(mmu_state_t *mmu, uint32_t logical_addr, uint64_t crp_root, uint32_t *pa_out);

// Attach a 68040 register file (the CPU's) to this MMU state: translation
// dispatches to the mmu040.c walker from here on.
void mmu_attach_mmu040(mmu_state_t *mmu, struct mmu040_state *m040);

// Fill one 4 KiB SoA page from an already-resolved translation.  Exposed for
// the 68040 walker (mmu040.c); handles host resolution, logpoint suppression,
// and TLB tracking exactly like the PMMU fill.  `writable` gates the write
// arrays (further limited by host writability).
void mmu_fill_soa_page(mmu_state_t *mmu, uint32_t logical_page, uint32_t physical_page, bool fill_super, bool fill_user,
                       bool writable);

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
            //
            // A read that the tables translate onto unmapped physical space
            // inside the board's bus-error window times out exactly as one
            // the TT registers pass through does: the II-family ROMs map
            // slot space through their tables (no TT register is set), and
            // the Slot Manager's probe of an empty slot must time out, skip
            // semantics, or it finds a phantom card.  Writes are dropped, as
            // on the TT path.
            const page_entry_t *ppe = memory_phys_page(phys_page >> MEM_PAGE_SHIFT);
            if (!write && memory_addr_faults_when_unmapped(phys_page) && (!ppe || (!ppe->host_rd && !ppe->dev))) {
                g_bus_error_is_pmmu = false;
                return false;
            }
            if (phys_page >= bus->fault_lo && phys_page < bus->fault_hi) {
                // A write entry the code-page marks refused is backed memory,
                // not a hole (RAM above fault_lo: the IIsi's bank B): the
                // slow path completes the store through the host page.
                uint8_t *host = write ? memory_phys_host(phys_page, NULL) : NULL;
                if (host && memory_host_is_code(host))
                    return true;
                g_bus_error_is_pmmu = false; // bus timeout: skip semantics
                return false;
            }
        }
    }
    return true;
}

// === The memory map's translation (mem_translate_if_t) ===

// Install `mmu` on `mem`: as the PMMU state its fast and slow paths drive
// (memory_map_set_pmmu, g_mmu) and as the map's translation, the one every
// MMU kind answers (memory_map_set_translate).  NULL removes both.
void mmu_install(memory_map_t *mem, mmu_state_t *mmu);

// === The machine.cpu.mmu inspectors (object model) ===
//
// Each 68K MMU's class lives next to its state: the 68030 PMMU's (pmmu030)
// and the MC68851's (pmmu851) in mmu.c, the 68040's (mmu040) in mmu040.c.
// All three answer translate, walk, map and peek the same way (the shapes are
// debug_mmu.h's); the macros below are for the member tables, which include
// object.h and debug_mmu.h.

// The PMMU classes: the CPU's `mmu` child on a 68030, or on a 68020 with an
// MC68851 in its socket (cpu_build_children).
extern const class_desc_t pmmu030_class;
extern const class_desc_t pmmu851_class;

// The methods every 68K MMU node shares (mmu.c): translate, walk and map
// through mmu_debug_translate, peek through the debug memory view.
value_t mmu68k_method_translate(struct object *self, const struct member *m, int argc, const value_t *argv);
value_t mmu68k_method_walk(struct object *self, const struct member *m, int argc, const value_t *argv);
value_t mmu68k_method_map(struct object *self, const struct member *m, int argc, const value_t *argv);
value_t mmu68k_method_peek(struct object *self, const struct member *m, int argc, const value_t *argv);
extern const arg_decl_t mmu68k_peek_args[];

// Index of descriptor's `format` argument (argv[2]) in its enum table;
// `dflt` when omitted.
int mmu68k_desc_format(int argc, const value_t *argv, const char *const *table, int dflt);

// descriptor's (addr, [count], [format]) table; the format vocabulary, its
// doc and its default are what differ between the MMU kinds.
#define MMU68K_DESC_ARGS(formats, format_doc, format_default)                                                          \
    {                                                                                                                  \
        {.name = "addr",                                                                                               \
         .kind = VK_UINT,                                                                                              \
         .presentation_flags = VFLAG_HEX,                                                                              \
         .doc = "physical address of the first descriptor"},                                                           \
            {.name = "count",                                                                                          \
             .kind = VK_UINT,                                                                                          \
             .validation_flags = OBJ_ARG_OPTIONAL,                                                                     \
             .default_value = &debug_mmu_desc_count_default,                                                           \
             .doc = "how many consecutive descriptors (at most 256)"},                                                 \
        {                                                                                                              \
            .name = "format", .kind = VK_ENUM, .enum_values = (formats), .validation_flags = OBJ_ARG_OPTIONAL,         \
            .doc = (format_doc), .default_doc = (format_default)                                                       \
        }                                                                                                              \
    }

// The shared methods as member-table entries (each table adds its own
// `descriptor` after them).
// clang-format off
#define MMU68K_METHODS                                                                                                 \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "translate",                                                                                              \
     .examples = EXAMPLES("machine.cpu.mmu.translate 0x40800000", "machine.cpu.mmu.translate 0x2000 supervisor=false"),                     \
     .doc = "Translate an address, side-effect-free (same shape on every MMU kind)",                                   \
     .method = {.result_doc = "{phys, valid, via, access}",                                                            \
                .args = debug_mmu_xlate_args, .nargs = DEBUG_MMU_XLATE_NARGS, .result = VK_MAP,                        \
                .fn = mmu68k_method_translate}},                                                                       \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "walk",                                                                                                   \
     .examples = EXAMPLES("machine.cpu.mmu.walk 0x40800000", "machine.cpu.mmu.walk 0x2000 supervisor=false"),             \
     .doc = "Translate an address and show every step: TT registers, root pointer, each table level read",           \
     .method = {.result_doc = "{phys, valid, via, access, steps: [{step, outcome, ...}]}",                              \
                .args = debug_mmu_xlate_args, .nargs = DEBUG_MMU_XLATE_NARGS, .result = VK_MAP,                        \
                .fn = mmu68k_method_walk}},                                                                            \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "map",                                                                                                    \
     .examples = EXAMPLES("machine.cpu.mmu.map", "machine.cpu.mmu.map 0 0x10000000 supervisor=false"),                 \
     .doc = "List the mapped address ranges: runs that translate linearly with the same via and access",            \
     .method = {.result_doc = "[{start, size, phys, via, access}]",                                             \
                .args = debug_mmu_map_args, .nargs = DEBUG_MMU_MAP_NARGS, .result = VK_LIST,                           \
                .fn = mmu68k_method_map}},                                                                             \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "peek",                                                                                                   \
     .examples = EXAMPLES("machine.cpu.mmu.peek 0x40800000", "machine.cpu.mmu.peek 0x400 2 physical"),                                                                          \
     .doc = "Read memory, logical (through the MMU) or physical; side-effect-free",                                    \
     .method = {.args = mmu68k_peek_args, .nargs = DEBUG_MMU_PEEK_NARGS, .result = VK_UINT, .fn = mmu68k_method_peek}}
// clang-format on

#endif // MMU_H
