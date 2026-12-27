// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// m68k_board.h
// The board runtime every 68k II/Quadra family shares (GLUE, MDU, OSS, MCU,
// MEMC, AV, V8): the board descriptor, the core every board's build engine
// emits (m68k_board_core_*), the PMMU and 040 bus-MMU builders, RAM-bank
// mirroring, the IRQ→IPL routing and bus reset.  The descriptor face of the I/O engine is m68k_board_io.h; the
// ROM overlay is m68k_board_overlay.h; the GLUE family itself is glue/glue.h.

#ifndef GS_MACHINES_RUNTIME_M68K_BOARD_H
#define GS_MACHINES_RUNTIME_M68K_BOARD_H

#include "asc.h" // asc_mix_t (board speaker fold)
#include "checkpoint.h"
#include "m68k_board_io.h"
#include "m68k_board_overlay.h"
#include "machine_irq.h" // machine_irq_route_t
#include "memory.h" // memory_interface_t
#include "rtc.h"
#include "scc.h"
#include "system_internal.h"
#include "via.h"

#include <stdbool.h>
#include <stdint.h>

struct mmu_state;

struct m68k_board_desc;

// --- The core every 68k board has, built by the engine (machine_build.h) --

// The 3.672 MHz clock the PALs, the BBU and the GLUE generate for the SCC:
// its RTxC on every 68k Mac, and its PCLK before the IIci.
#define MAC_SCC_CLOCK_HZ 3672000u

// What a board's core has beyond the objects every 68k board has.
enum {
    M68K_CORE_VIA2 = 1 << 0, // a second VIA (the GLUE boards); the others have a chip in its place
    M68K_CORE_NO_IRQ_ROUTER = 1 << 1, // the chipset routes the interrupts and holds their state (the IIfx's OSS)
    M68K_CORE_SCC_PCLK_3672 = 1 << 2, // the SCC's PCLK is 3.672 MHz (the boards before the IIci), not 7.8336 MHz
};

// The objects every 68k board has, emitted in the order the core and the
// low-speed builders made them: memory (the board's bus-error window from
// `desc`), cpu (the profile's model), scheduler (the CPU's CPI),
// interrupt_router, rtc and serial (the SCC); then via1, and via2 -- named
// so, they are the families' event sources.  `flags`: M68K_CORE_*.
struct object_emit;
struct machine_build_params;
void m68k_board_core_children(struct object_emit *e, const struct machine_build_params *p,
                              const struct m68k_board_desc *desc, unsigned flags);

// What a board straps onto its VIAs (their parameters, via_params_t): the
// input pins it ties low -- the machine-ID bits -- and whether their timers
// run from the CPU clock exactly (via_set_exact_clock) rather than through
// the rounded integer divisor.
typedef struct m68k_core_vias {
    uint8_t via1_strap_low[2], via2_strap_low[2]; // port A, port B
    bool exact_clock;
} m68k_core_vias_t;

// m68k_board_core_children with the board's VIA straps (NULL: none).
void m68k_board_core_children_vias(struct object_emit *e, const struct machine_build_params *p,
                                   const struct m68k_board_desc *desc, unsigned flags, const m68k_core_vias_t *vias);

// Typed pointers to those objects, kept by the family's part of the machine
// node (machine_build.h: a parent keeps typed pointers to its own children).
typedef struct m68k_core {
    via_t *via1;
    via_t *via2; // NULL on a board without one
    scc_t *scc;
    rtc_t *rtc;
} m68k_core_t;

// The family construct's first step: `core` filled from the machine node's
// children, the SCC's clocks, and no uncached-read price until the board
// sets one.  `machine` is the machine node.
void m68k_board_core_construct(config_t *cfg, struct object *machine, m68k_core_t *core);

// How a board wires the core: the receivers of each VIA's ports and shift
// register, and of the SCC's and each VIA's interrupt (an interrupt left NULL
// goes to the family default, m68k_board_*_irq; a port or shift register
// left NULL stays unconnected, for the family's connect to join to a chip).
// The board's receivers' context is `board` (NULL: the config); the
// family defaults' is the config, whose interrupt router they drive.
typedef struct m68k_board_wiring {
    void *board;
    void (*scc_irq)(void *context, bool active);
    void (*via1_pa)(void *context, uint8_t level, uint8_t changed);
    void (*via1_pb)(void *context, uint8_t level, uint8_t changed);
    void (*via1_sr)(void *context, uint32_t byte);
    void (*via1_irq)(void *context, bool active);
    void (*via2_pa)(void *context, uint8_t level, uint8_t changed);
    void (*via2_pb)(void *context, uint8_t level, uint8_t changed);
    void (*via2_sr)(void *context, uint32_t byte);
    void (*via2_irq)(void *context, bool active);
} m68k_board_wiring_t;

// The family connect's share: the SCC's and the VIAs' connections as `w`
// says.  The RTC is the family's to connect: on VIA1's port B, or behind a
// companion (Egret, Cuda).
void m68k_board_core_connect(config_t *cfg, const m68k_core_t *core, const m68k_board_wiring_t *w);

// A receiver for a shift register whose bytes go nowhere on this board: the
// shift register has a device on its far end that ignores them (so an
// externally clocked shift-out still completes on the VIA's own timer).
void m68k_board_sr_ignored(void *context, uint32_t byte);

// Shared IRQ callbacks: route the SCC / VIA1 / VIA2 interrupt line to the
// CPU IPL via m68k_board_update_ipl.  Identical across se30/iicx/iix, and
// taken by the MDU and MCU for the lines they route the same way.
void m68k_board_scc_irq(void *context, bool active);
void m68k_board_via1_irq(void *context, bool active);
void m68k_board_via2_irq(void *context, bool active);

// One DRAM bank as a memory controller places it.
typedef struct m68k_board_bank {
    uint32_t start; // the physical address the controller decodes it from
    uint32_t size; // installed bytes (0 = an empty bank)
    uint32_t image_off; // where its bytes live in the flat RAM image
} m68k_board_bank_t;

// One window of a memory controller's RAM decode: [base, base + len) shows
// `size` bytes of the flat RAM image from `image_off`, repeating.
typedef struct m68k_board_ram_window {
    uint32_t base, len, image_off, size;
} m68k_board_ram_window_t;

#define M68K_BOARD_RAM_WINDOWS 16

// A memory controller's RAM decode as a claim (memory.h) over its reach:
// nothing until the controller first decodes, then the windows of its last
// decode -- a snapshot, so a register written while the decode is held
// (the ROM overlay over low memory) takes effect at the next decode, not at
// the next page lookup.  Where two windows meet, the later one wins.  Not
// saved: a restore decodes again from the restored registers.
typedef struct m68k_board_ram {
    config_t *cfg;
    uint32_t reach;
    bool decoded;
    int n;
    m68k_board_ram_window_t w[M68K_BOARD_RAM_WINDOWS];
} m68k_board_ram_t;

// Register the claim over [0, reach), once, at construction.
void m68k_board_ram_claim(config_t *cfg, m68k_board_ram_t *ram, uint32_t reach, const char *name);

// Decode: the RAM shows these windows from now on.  `mmu` (NULL: none) has
// its TLB flushed (the 040 boards pass the CPU's MMU, cpu_mmu).
void m68k_board_ram_decode(m68k_board_ram_t *ram, const m68k_board_ram_window_t *w, int n, struct mmu_state *mmu);

// Decode a memory controller's bank placement.  A populated bank decodes
// from its start up to whichever populated bank starts next above it, or
// `window` bytes if none does, and mirrors its size through that span --
// the boot ROMs size a bank by parking it on a window boundary and finding
// where its image repeats.  `span` (0: none) caps every bank's decode at the
// controller's reach.
void m68k_board_map_banks(const m68k_board_bank_t *banks, int count, uint32_t window, uint32_t span,
                          m68k_board_ram_t *ram, struct mmu_state *mmu);

struct nubus_slot_decl;

// The 68k board descriptor: the per-machine HARDWARE DATA,
// chipset-neutral, instantiated by EVERY II-family machine (GLUE se30/iicx/iix,
// MDU+RBV iici/iisi, OSS+FMC iifx) and consumed at init time by the shared
// helpers — m68k_board_strap_mmu (ROM window), the family I/O bind (io_ranges +
// mirror + unmapped), the slot cards' mapping and the bus-error range.  Pure data;
// the family-specific device construction stays a code path (see each init).
// The field set every 68k board descriptor shares, and that the shared code
// reads: m68k_board_io_install takes io_ranges / io_mirror_mask / io_unmapped_read,
// m68k_board_strap_mmu takes rom_base, and m68k_board_core_children passes the
// bus-error pair to the memory map.  The MCU and AV descriptors EMBED this rather
// than redeclaring the fields -- which is what lets
// the 040 boards (quadra040.c) and the AV boards hand their common part to
// m68k_board_io_install
// instead of each carrying its own copy of the same four assignments.
//
// Keeping it in one struct also keeps its documentation in one place.  The
// io_unmapped_read note below is load-bearing and was previously written out
// here while the other two descriptors said only "unmapped-read value inside
// the island", so a reader of mcu.h or av.h had no way to know the field
// mattered.
typedef struct m68k_board_desc {
    const char *chipset; // "GLUE" / "MDU+RBV" / "OSS+FMC" (tracing/diagnostics)
    uint32_t rom_base, rom_end; // MMU ROM window (GLUE $40000000-$50000000; MDU/OSS differ)
    const board_io_range_t *io_ranges; // the shared engine's ordered window table
    uint32_t io_mirror_mask; // I/O island mirror mask (GLUE $1FFFF; MDU/OSS $3FFFF)
    // Value an undecoded address inside the I/O island reads back.  On real
    // hardware nothing drives the bus there, so pull-ups float it high — the
    // same reasoning memory.c applies to unmapped physical space ("floating
    // bus, pull-up resistors").  0xFF for every machine; a machine that
    // genuinely drives a decoded 0 should model that window explicitly rather
    // than lowering this.
    //
    // This is load-bearing, not cosmetic.  MacTest 2.11's sound test reads the
    // VIA2 IFR at island $3A00 unconditionally — the IIci has no VIA2 there, so
    // the read floats — and checks bit 4.  With a 0 fill the bit read clear and
    // the machine was condemned as a bad logic board.
    uint8_t io_unmapped_read;
    uint32_t bus_err_lo, bus_err_hi; // unmapped-region bus-error window
    // A bus-error window INSIDE the 256 MB I/O window, as offsets from its
    // base (desc->rom_end), tested before the island mirror is applied.  An
    // empty window (lo > hi, or both 0) means the island mirrors over the
    // whole I/O window.  The IIci uses it for its cache-card connector
    // ($5200_0000-$52FF_FFFF): the card decodes that range itself and the
    // board provides no select, so with no card fitted nothing answers and
    // the access times out.  Mirroring the island there made VIA1 answer
    // the cache tag/data probes and MacTest Pro reported a failed cache card.
    uint32_t io_berr_lo, io_berr_hi;
    asc_mix_t asc_mix; // speaker fold of the ASC stereo pair (SE/30 sums; IIx/IIcx take A)
    // The clock on the SCC's RTxC pins, the serial ports' baud-rate reference
    // (Hz).  0: 3.672 MHz (MAC_SCC_CLOCK_HZ, C3.7M), which the PALs, the BBU
    // and the GLUE and RBV boards' general logic make for it; the IIfx's PIC
    // makes 3.6864 MHz.
    uint32_t scc_rtxc_hz;
    // The SCC's PCLK, the clock its internal logic runs on (Hz).  0: C8M
    // (7.8336 MHz), the IIci's, IIsi's, IIfx's and later boards', unless the
    // core flag M68K_CORE_SCC_PCLK_3672 says C3.7M.  The II,
    // IIx, IIcx and SE/30 run it from C3.7M (3.672 MHz): Macintosh Hardware
    // Overview, rev. 2 (1991), p. 53.
    uint32_t scc_pclk_hz;
} m68k_board_desc_t;

// Strap the CPU's MMU (machine.cpu.mmu, the CPU makes it) with what the board
// decides about it: a translated access with nothing behind it in
// [ram_reach, rom_base) times out (`ram_reach` is how far the memory
// controller decodes RAM: the profile's ram_max on the 030 boards, the 1 GiB
// RAM aperture on the 040's), and TT1 from power-on (`tt1`, 0: none; a
// 68030's only).  No-op on a machine whose CPU has no MMU.  Returns the MMU
// (NULL: none).
struct mmu_state *m68k_board_strap_mmu(config_t *cfg, uint32_t ram_reach, uint32_t rom_base, uint32_t tt1);

// IRQ source bits driven into the interrupt router.  GLUE routes them to fixed IPLs:
// VIA1→1, VIA2→2, SCC→4, NMI→7.  The one set for the whole family (the
// per-machine SE30_IRQ_* / IICX_IRQ_* aliases are gone).
#define M68K_BOARD_IRQ_VIA1 (1 << 0)
#define M68K_BOARD_IRQ_VIA2 (1 << 1)
#define M68K_BOARD_IRQ_SCC  (1 << 2)
#define M68K_BOARD_IRQ_NMI  (1 << 3)

// The GLUE family's IRQ routing table (machine_irq.h; sentinel-terminated),
// shared by the MDU and MCU, whose level-2 source is the RBV / VIA2.
// Exposed for the IRQ-routing unit test.
const machine_irq_route_t *m68k_board_irq_routes(void);

// Set/clear an IRQ source bit and re-derive the CPU IPL (highest active wins).
void m68k_board_update_ipl(config_t *cfg, int source, bool active);

// A model shim, not hardware: a supervisor-only transparent translation of
// $F0000000-$FFFFFFFF (NuBus slot space) in both directions, preset on the
// GLUE boards, the IIsi and the IIfx.  A reset clears TT1.E on a real 68030
// and no II-family ROM sets it (the IIx/IIcx/SE/30 and IIfx ROMs never load
// TT0/TT1; the IIsi's loads 0), so on the real machines every slot access
// goes through the ROM's tables -- in 24-bit mode, which folds a
// $Fssxxxxx pointer to $Fs0xxxxx.  Two models still depend on the shim:
// the 8*24 GC's GCQD command-block window (placed at the minor-slot offset
// $s08C00, where GCQD's 24-bit-form pointer lands only through the shim)
// and the substitute declaration ROM for the 8*24 (Sad Mac $0F/$0A on a
// 24-bit IIcx without it).  Remove the shim with them (review CORE-003).
// RWM = 1 keeps the both-directions behaviour the model has always had;
// the old value $F00F8043 (RWM = 0, R/W = 0) is write-only under the
// MC68030 decode.
#define M68K_BOARD_TT1_NUBUS_SUPER 0xF00F8143u

// The receiver of a board's power-off request (a pulse whose context is the
// config_t): the supply goes, so the machine stops.  The RBV's RvPowerOff,
// the Egret/Caboose PwrDown, and the GLUE boards' VIA2 PB2 all end here.
void m68k_board_power_off(void *cfg, uint32_t word);

// The VIA1 lines every ADB-era 68k board wires the same way, for its port
// callbacks: PA5 (vHeadSel) is the floppy drives' SEL line; PB4/PB5 (ST0/ST1)
// are the ADB state lines and PB0-PB2 the RTC's enable, clock and data.
struct adb_xcvr;
struct floppy;
void m68k_board_via1_head_sel(struct floppy *floppy, uint8_t port_a);
void m68k_board_via1_adb_rtc(struct adb_xcvr *x, rtc_t *rtc, uint8_t port_b);

#endif // GS_MACHINES_RUNTIME_M68K_BOARD_H
