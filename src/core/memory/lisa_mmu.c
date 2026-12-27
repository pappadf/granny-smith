// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// lisa_mmu.c
// Apple Lisa custom segment MMU. See lisa_mmu.h and docs/reference/machines/lisa/lisa.md §4-7.
//
// Translation model (verified against the rev-H boot ROM source,
// "Lisa Boot ROM RM248.{E,K}.TEXT"):
//
//  * 24-bit logical address = segment(23-17) | page(16-9) | byte(8-0).
//  * Each segment has a 12-bit SOR (physical page-number origin) and a 12-bit
//    SLR (bits 11-8 = access/space code, bits 7-0 = length in pages, two's
//    complement) per context.  4 contexts x 128 segments.
//  * START (setup) mode is set at power-on.  While START is set, logical bit 14
//    switches: bit14=0 -> special-I/O directly (MMU bypassed: ROM if bit15=0,
//    descriptor RAM if bit15=1); bit14=1 -> normal segment translation.  The
//    boot ROM programs the descriptor RAM under START (bit14=0 writes to
//    $xx8000/$xx8008), then strobes SETUP off ($00FCE012) to enter "map land".
//  * Descriptor-RAM access uses the RAW SEG1/SEG2 latch context (NO supervisor
//    override) — proven by the ROM's CONCHK context test.  Normal translation
//    forces context 0 in supervisor mode.
//  * SETUP strobe polarity per the ROM equates: $00FCE010 = SETUP ON (START),
//    $00FCE012 = SETUP OFF.  (docs/reference/machines/lisa/lisa.md §6.1 lists these reversed — the ROM
//    source is authoritative.)

#include "lisa_mmu.h"
#include "description.h"

#include "checkpoint.h" // system_{read,write}_checkpoint_data are macros
#include "cpu.h"
#include "debug.h"
#include "debug_mmu.h"
#include "memory.h"
#include "object.h"
#include "scheduler.h"
#include "system_internal.h" // config_t, the machine a construct builds into

#include "log.h"
#include <stdlib.h>
#include <string.h>

LOG_CLASS(lisa_mmu);

// Lisa video timing (docs/reference/machines/lisa/lisa.md §8): the state machine scans 379 lines of 720
// pixels at the 5.09375 MHz CPU clock, ~60 Hz vertical.  The Status Register
// vertical-retrace bit (bit 2) is held set for ~90 µs after retrace begins.
#define LISA_FRAME_CYCLES   84896u // 5,093,750 Hz / 60 Hz ≈ one displayed frame
#define LISA_RETRACE_CYCLES 458u // ~90 µs vertical-retrace window

// SLR access/space codes (bits 11-8).
#define ACC_MEM_RO_STK 0x4 // 0100 main memory, read-only, stack
#define ACC_MEM_RO     0x5 // 0101 main memory, read-only
#define ACC_MEM_RW_STK 0x6 // 0110 main memory, read/write, stack
#define ACC_MEM_RW     0x7 // 0111 main memory, read/write
#define ACC_IO         0x9 // 1001 I/O space
#define ACC_INVALID    0xC // 1100 page invalid
#define ACC_SPECIAL    0xF // 1111 special-I/O (ROM + MMU registers)

// Routing decision for a resolved access.
typedef enum {
    L_FAULT = 0, // limit / invalid / read-only violation → bus error
    L_RAM, // main memory: .phys is the 21-bit physical address
    L_IO, // I/O space:   .phys is the physical I/O address
    L_ROM, // special-I/O ROM: .phys is the ROM byte offset
    L_MMUREG, // special-I/O descriptor RAM: .seg/.ctx/.sor select the register
} lisa_route_t;

typedef struct {
    lisa_route_t route;
    uint32_t phys; // RAM/IO physical address, or ROM offset
    int seg; // MMU register segment (0-127)
    int ctx; // MMU register context (0-3)
    bool reg_is_sor; // MMU register: SOR (true) vs SLR (false)
    bool serial; // L_ROM: special-I/O physical bit 15 set -- the serial-number PROM
    bool timeout; // L_FAULT: an empty expansion slot timed out (Status Register BUST/)
} lisa_resolved_t;

// One registered physical-I/O device range.
typedef struct {
    uint32_t base; // physical I/O base
    uint32_t size; // span in bytes
    const memory_interface_t *iface;
    void *dev;
} lisa_io_dev_t;

#define LISA_MAX_IO_DEVS 12

struct lisa_mmu {
    uint8_t *ram;
    uint32_t ram_size;
    uint32_t ram_min; // physical base of installed RAM (Lisa memory boards sit high)
    uint32_t ram_max; // physical end (exclusive); RAM occupies [ram_min, ram_max)
    uint8_t *rom;
    uint32_t rom_size; // 16 KB

    uint16_t sor[4][128]; // 12-bit origin (physical page number) per context
    uint16_t slr[4][128]; // 12-bit limit/access per context

    bool start; // START / SETUP latch (set at power-on)
    uint8_t seg1; // context selector bit 1
    uint8_t seg2; // context selector bit 2

    uint8_t vidlatch; // Video Address Latch ($00E800): A15-A20 of framebuffer
    bool vtir_enabled; // vertical-retrace interrupt enable (VTMSK)
    bool vbl_active; // a latched VBL interrupt: forces the status read's retrace bit until read
    struct scheduler *sched; // clock source for the cycle-accurate retrace bit
    bool vertical; // vertical-retrace latch: 1 while in retrace (Status Register bit 2 reads 0)
    uint64_t last_retrace_frame; // frame index of the last retrace-window rising edge
    uint32_t serial_ctr; // serial-number PROM bit-stream read counter (RDSERN)

    // Parity-circuitry test (PARTST) support.
    bool wwp_on; // write-wrong-parity mode (DG2ON/DG2OFF strobes)
    bool parity_detect; // parity-error detection enabled (PARON/PAROFF)
    uint32_t bad_par_gran; // 64-byte granule (phys >> 6) written with bad parity (~0 = none)
    uint32_t mealtch; // Memory Error Address latch: A6-A20 in bits 1-15, bit 0 = video access
    bool hard_error; // HDER/ latched by a parity error, cleared by PAROFF (Status bit 1 reads 0)
    bool bus_timeout; // BUST/ latched by an empty-slot timeout, cleared by reading the latch (Status bit 3 reads 0)
    line_t nmi; // the level-7 parity NMI (lisa_mmu_nmi), driven on every assertion
    pulse_t vbl_ack; // OS read of the Status Register acks the latched VBL IRQ (lisa_mmu_vbl_ack)

    lisa_io_dev_t io[LISA_MAX_IO_DEVS];
    int io_count;
};

lisa_mmu_t *g_lisa_mmu = NULL;

// === Lifecycle =============================================================

lisa_mmu_t *lisa_mmu_init(uint8_t *ram, uint32_t ram_size, uint8_t *rom, uint32_t rom_size, bool ram_high) {
    lisa_mmu_t *m = (lisa_mmu_t *)calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->ram = ram;
    m->ram_size = ram_size;
    // Lisa memory boards populate the address space down from $100000: the
    // board in slot 2 ends there and the slot-1 board sits above it, so RAM
    // starts at $100000 less the slot-2 board -- 512 KB (one 512 KB board)
    // [$80000,$100000), 1 MB (two 512 KB) [$80000,$180000), 1.5 MB (a 1 MB
    // board over a 512 KB one) [$80000,$200000), 2 MB (two 1 MB) [0,$200000).
    // The boot ROM's MEMSIZ scans up from 0 and reports this base as MINMEM
    // ($2A4); the OS lays out real memory (and the kernel stack at the top of
    // it) relative to that base.  With RAM wrongly based at 0 below 2 MB, the
    // OS placed the kernel stack on a non-existent high page.
    // The Macintosh XL (ram_high=false) keeps RAM at 0: MacWorks' framebuffer and
    // boot path live in low memory.
    uint32_t slot2_board = ram_size >= 0x200000u ? 0x100000u : 0x80000u;
    m->ram_min = ram_high ? 0x100000u - slot2_board : 0u;
    m->ram_max = m->ram_min + ram_size;
    if (m->ram_max > 0x200000u)
        m->ram_max = 0x200000u;
    m->rom = rom;
    m->rom_size = rom_size;
    // Power-on: START set, descriptor RAM cleared. Cleared descriptors read
    // back as 0, which the ROM's context test relies on (contexts 1-3 must NOT
    // match context 0's programmed values).
    m->start = true;
    m->vidlatch = 0;
    m->bad_par_gran = 0xFFFFFFFFu; // no bad-parity location
    return m;
}

// Power the MMU up again without rebuilding it: the guest-visible fields
// lisa_mmu_init sets (calloc plus the explicit START/bad-granule values),
// leaving the wiring -- RAM/ROM pointers, I/O devices, callbacks -- alone.
void lisa_mmu_power_on(lisa_mmu_t *m) {
    if (!m)
        return;
    memset(m->sor, 0, sizeof(m->sor)); // descriptor RAM, as at construction
    memset(m->slr, 0, sizeof(m->slr));
    m->start = true; // "satisfied automatically at power-on time"
    m->seg1 = m->seg2 = 0;
    m->vidlatch = 0;
    m->vtir_enabled = false;
    m->vbl_active = false;
    m->vertical = false;
    m->last_retrace_frame = 0;
    m->serial_ctr = 0;
    m->wwp_on = m->parity_detect = false;
    m->bad_par_gran = 0xFFFFFFFFu; // no bad-parity location
    m->mealtch = 0;
    m->hard_error = m->bus_timeout = false;
    line_restore(&m->nmi, false); // the driver's level; the receiver powers on itself
}

void lisa_mmu_delete(lisa_mmu_t *m) {
    if (!m)
        return;
    if (g_lisa_mmu == m)
        g_lisa_mmu = NULL;
    free(m);
}

// Serialise the Lisa segment MMU's guest state, in one canonical order shared
// by save and restore.
//
// This was a symmetric NO-OP -- `(void)m; (void)cp;` on both sides -- which is
// why nothing ever noticed: a save wrote zero bytes and a restore read zero
// bytes, so the stream stayed consistent and only the MACHINE came back wrong.
// Lost were sor[4][128] and slr[4][128], i.e. 4 KiB of descriptor RAM covering
// the entire address space, plus every latch below.  lisa_mmu_init hard-sets
// start = true and zeroes the descriptors, so a restored machine resumed a
// mid-boot CPU against a POWER-ON MMU: `start` re-routes every low access to
// ROM/descriptor RAM and every mapped segment reads slr = 0, which is below
// ACC_MEM_RO_STK, so it faults.
//
// The guest state goes through a fixed-width snapshot (lisa_mmu_cp_t): the
// struct interleaves host pointers (rom, sched, the NMI and VBL-ack lines,
// the io[] table) with guest state, so there is no single prefix to take,
// and every `bool` is staged as a byte, so whatever the file holds reads
// back as 0 or 1.  The same list serves save, restore and the block's
// check.  The stream is build-ID gated, so widening it later is free as
// long as both halves move together.
typedef struct {
    uint16_t sor[4][128]; // descriptor RAM: origin per context
    uint16_t slr[4][128]; // descriptor RAM: limit/access
    uint8_t start; // START/SETUP latch
    uint8_t seg1, seg2; // context selector bits
    uint8_t vidlatch; // framebuffer base A15-A20
    uint8_t vtir_enabled;
    uint8_t vbl_active;
    uint8_t vertical; // retrace latch
    uint8_t wwp_on, parity_detect; // parity-test state
    uint8_t hard_error, bus_timeout; // Status Register latches
    uint8_t nmi; // the parity NMI line's level (the driver's state)
    uint64_t last_retrace_frame;
    uint32_t serial_ctr; // RDSERN bit-stream cursor
    uint32_t bad_par_gran;
    uint32_t mealtch;
} lisa_mmu_cp_t;

#define LISA_MMU_CP_FIELDS(OP, cp, c)                                                                                  \
    CP_ARRAY(OP, cp, (c)->sor);                                                                                        \
    CP_ARRAY(OP, cp, (c)->slr);                                                                                        \
    CP_FIELD(OP, cp, (c)->start);                                                                                      \
    CP_FIELD(OP, cp, (c)->seg1);                                                                                       \
    CP_FIELD(OP, cp, (c)->seg2);                                                                                       \
    CP_FIELD(OP, cp, (c)->vidlatch);                                                                                   \
    CP_FIELD(OP, cp, (c)->vtir_enabled);                                                                               \
    CP_FIELD(OP, cp, (c)->vbl_active);                                                                                 \
    CP_FIELD(OP, cp, (c)->vertical);                                                                                   \
    CP_FIELD(OP, cp, (c)->last_retrace_frame);                                                                         \
    CP_FIELD(OP, cp, (c)->serial_ctr);                                                                                 \
    CP_FIELD(OP, cp, (c)->wwp_on);                                                                                     \
    CP_FIELD(OP, cp, (c)->parity_detect);                                                                              \
    CP_FIELD(OP, cp, (c)->bad_par_gran);                                                                               \
    CP_FIELD(OP, cp, (c)->mealtch);                                                                                    \
    CP_FIELD(OP, cp, (c)->hard_error);                                                                                 \
    CP_FIELD(OP, cp, (c)->bus_timeout);                                                                                \
    CP_FIELD(OP, cp, (c)->nmi)

// Between the snapshot and the live MMU, in the direction OP names.
#define LISA_MMU_STAGE_FIELDS(OP, c, m)                                                                                \
    OP((c)->sor, (m)->sor);                                                                                            \
    OP((c)->slr, (m)->slr);                                                                                            \
    OP##_BOOL((c)->start, (m)->start);                                                                                 \
    OP((c)->seg1, (m)->seg1);                                                                                          \
    OP((c)->seg2, (m)->seg2);                                                                                          \
    OP((c)->vidlatch, (m)->vidlatch);                                                                                  \
    OP##_BOOL((c)->vtir_enabled, (m)->vtir_enabled);                                                                   \
    OP##_BOOL((c)->vbl_active, (m)->vbl_active);                                                                       \
    OP##_BOOL((c)->vertical, (m)->vertical);                                                                           \
    OP((c)->last_retrace_frame, (m)->last_retrace_frame);                                                              \
    OP((c)->serial_ctr, (m)->serial_ctr);                                                                              \
    OP##_BOOL((c)->wwp_on, (m)->wwp_on);                                                                               \
    OP##_BOOL((c)->parity_detect, (m)->parity_detect);                                                                 \
    OP((c)->bad_par_gran, (m)->bad_par_gran);                                                                          \
    OP((c)->mealtch, (m)->mealtch);                                                                                    \
    OP##_BOOL((c)->hard_error, (m)->hard_error);                                                                       \
    OP##_BOOL((c)->bus_timeout, (m)->bus_timeout)

// Whether a snapshot holds values the MMU can take: the context selector
// bits index the descriptor RAM, and a descriptor is 12 bits.
static bool lisa_mmu_cp_valid(const lisa_mmu_cp_t *c) {
    if (c->seg1 > 1 || c->seg2 > 1)
        return false;
    for (int ctx = 0; ctx < 4; ctx++)
        for (int seg = 0; seg < 128; seg++)
            if ((c->sor[ctx][seg] | c->slr[ctx][seg]) & ~0x0FFFu)
                return false;
    return true;
}

void lisa_mmu_checkpoint(lisa_mmu_t *m, checkpoint_t *cp) {
    if (!m || !cp)
        return;
    lisa_mmu_cp_t c;
    memset(&c, 0, sizeof c);
    LISA_MMU_STAGE_FIELDS(CP_STAGE_OUT, &c, m);
    c.nmi = line_get(&m->nmi) ? 1u : 0u;
    LISA_MMU_CP_FIELDS(system_write_checkpoint_data, cp, &c);
}

void lisa_mmu_checkpoint_restore(lisa_mmu_t *m, checkpoint_t *cp) {
    if (!m || !cp)
        return;
    lisa_mmu_cp_t c;
    memset(&c, 0, sizeof c);
    LISA_MMU_CP_FIELDS(system_read_checkpoint_data, cp, &c);
    // The check refused a block out of range; mask anyway, so nothing a
    // file holds can index past the descriptor RAM.
    c.seg1 &= 1u;
    c.seg2 &= 1u;
    for (int ctx = 0; ctx < 4; ctx++)
        for (int seg = 0; seg < 128; seg++) {
            c.sor[ctx][seg] &= 0x0FFFu;
            c.slr[ctx][seg] &= 0x0FFFu;
        }
    LISA_MMU_STAGE_FIELDS(CP_STAGE_IN, &c, m);
    line_restore(&m->nmi, c.nmi != 0);
}

// The block's check: refused before the running machine is destroyed.
static bool lisa_mmu_checkpoint_check(checkpoint_t *cp) {
    lisa_mmu_cp_t c;
    memset(&c, 0, sizeof c);
    LISA_MMU_CP_FIELDS(system_read_checkpoint_data, cp, &c);
    return !checkpoint_has_error(cp) && lisa_mmu_cp_valid(&c);
}

void lisa_mmu_map_io(lisa_mmu_t *m, uint32_t phys_base, uint32_t size, const memory_interface_t *iface, void *dev) {
    if (!m || m->io_count >= LISA_MAX_IO_DEVS)
        return;
    m->io[m->io_count].base = phys_base;
    m->io[m->io_count].size = size;
    m->io[m->io_count].iface = iface;
    m->io[m->io_count].dev = dev;
    m->io_count++;
}

uint32_t lisa_mmu_video_base(const lisa_mmu_t *m) {
    if (!m)
        return 0;
    // Latch holds A15-A20; framebuffer physical base = latch << 15.  Return the
    // offset into the installed-RAM buffer (RAM is based at ram_min, not 0).
    uint32_t base = (uint32_t)m->vidlatch << 15;
    if (base >= m->ram_min && base < m->ram_max)
        return base - m->ram_min;
    if (m->ram_size) // fallback: keep within the buffer
        return base & (m->ram_size - 1);
    return base;
}

bool lisa_mmu_vbl_enabled(const lisa_mmu_t *m) {
    return m && m->vtir_enabled;
}

void lisa_mmu_set_vbl_active(lisa_mmu_t *m, bool active) {
    if (m)
        m->vbl_active = active;
}

pulse_t *lisa_mmu_vbl_ack(lisa_mmu_t *m) {
    return &m->vbl_ack;
}

void lisa_mmu_set_clock(lisa_mmu_t *m, struct scheduler *sched) {
    if (m)
        m->sched = sched;
}

// === Control-block strobes & registers ($00E000-$00FFFF physical) ==========

// Strobe a control latch.  Triggered by ANY access (read or write) to a strobe
// address in $00E000-$00E01E; the data value is ignored.
static void lisa_strobe(lisa_mmu_t *m, uint32_t phys) {
    switch (phys & 0x1E) {
    case 0x08:
        m->seg1 = 0;
        break; // SEG1OFF  $E008
    case 0x0A:
        m->seg1 = 1;
        break; // SEG1ON   $E00A
    case 0x0C:
        m->seg2 = 0;
        break; // SEG2OFF  $E00C
    case 0x0E:
        m->seg2 = 1;
        break; // SEG2ON   $E00E
    case 0x10:
        m->start = true;
        break; // SETUPON  $E010 (START on)
    case 0x12:
        m->start = false;
        break; // SETUP    $E012 (START off)
    case 0x18:
        m->vtir_enabled = false;
        m->vertical = false; // VTIRDIS also clears the retrace latch (Status bit 2 → 1)
        break; // VTIRDIS $E018
    case 0x1A:
        m->vtir_enabled = true;
        break; // VTIRENB $E01A
    case 0x14: // SFMSK off $E014
    case 0x16: // SFMSK on  $E016
        break; // soft (ECC-corrected) errors are not modelled
    case 0x04:
        m->wwp_on = false;
        break; // DG2OFF $E004 (write-wrong-parity off)
    case 0x06:
        m->wwp_on = true;
        break; // DG2ON  $E006 (write-wrong-parity on)
    case 0x1C: // PAROFF $E01C: disable parity detect + clear any latched error
        m->parity_detect = false;
        m->hard_error = false;
        line_drive(&m->nmi, false);
        break;
    case 0x1E:
        m->parity_detect = true;
        break; // PARON $E01E (parity detect on)
    default:
        break; // $E000/$E002: DIAG1 latch — cosmetic for now
    }
}

// The level-7 parity NMI (the machine routes it to the CPU's IPL).
line_t *lisa_mmu_nmi(lisa_mmu_t *m) {
    return &m->nmi;
}

// Read the Status Register byte (Lisa Hardware Manual, Figure 2-19): bit 0
// soft error, bit 1 hard error, bit 2 vertical retrace, bit 3 bus timeout.
// All four are ACTIVE-LOW: 0 means asserted.  Soft errors are not modelled
// (bit 0 reads 1); a parity error latches the hard error until PAROFF; an
// empty expansion slot's timeout latches the bus timeout until the Memory
// Error Address latch is read.  Bits 4-7 read 0.
static uint8_t lisa_status_byte(lisa_mmu_t *m) {
    // Status Register bit 2 = vertical retrace, modelled as the real hardware
    // (docs/reference/machines/lisa/lisa.md §7.4).  The bit is ACTIVE-LOW:
    // the video state machine drives it 0 while in vertical retrace and 1 during
    // active scan.  `vertical` is a latch set on the rising edge into each frame's
    // ~90 µs retrace window (a pure function of the cycle counter), cleared during
    // active scan and by the VTIR-disable strobe ($E018).  The ROM's VIDTST waits
    // for bit 2 = 0 (retrace), then strobes VTIRDIS and expects bit 2 = 1 — which
    // works precisely because VTIRDIS clears the latch.  No per-read toggle.
    if (m->sched) {
        uint64_t now = scheduler_cpu_cycles(m->sched);
        uint64_t frame = now / LISA_FRAME_CYCLES;
        if ((now % LISA_FRAME_CYCLES) < LISA_RETRACE_CYCLES) {
            if (frame != m->last_retrace_frame) { // rising edge into a new frame's retrace
                m->vertical = true;
                m->last_retrace_frame = frame;
            }
        } else {
            m->vertical = false; // active scan
        }
    }
    // A latched VBL interrupt (vbl_active) forces "in retrace" so the OS's IPL-1
    // handler, which reads this bit to identify the source, confirms the VBL even
    // if it is serviced past the cycle-accurate retrace window (the kernel was
    // masked).  Reading the Status Register is the OS's VBL acknowledge: clear the
    // latch and drop the IRQ.  This matches the real hardware's edge-fired latched
    // video IRQ — our prior 458-cycle pulse dropped
    // the VBL whenever the kernel was masked through the window, so a freshly
    // dispatched process ran before the VBL-driven segment load.
    bool in_retrace = m->vertical || m->vbl_active;
    if (m->vbl_active) {
        m->vbl_active = false;
        pulse_fire(&m->vbl_ack, 0);
    }
    uint8_t v = (uint8_t)((1u << 0) | (m->hard_error ? 0u : 1u << 1) | (m->bus_timeout ? 0u : 1u << 3));
    return in_retrace ? v : (uint8_t)(v | (1u << 2)); // active-low: 0 in retrace, bit-2 set otherwise
}

// Read the Memory Error Address latch (a 16-bit register at $F000).  The
// read resets a latched bus timeout (Lisa Hardware Manual 4.7).  A byte read
// takes its half of the word; a long is two word reads of the register.
static uint32_t lisa_mealtch_read(lisa_mmu_t *m, uint32_t phys, unsigned size) {
    uint32_t v = m->mealtch & 0xFFFFu;
    m->bus_timeout = false;
    if (size == 1)
        return (phys & 1) ? (v & 0xFFu) : (v >> 8);
    return size == 4 ? (v << 16) | v : v;
}

// Read / write `size` bytes on a registered device by the interface
// contract (memory.h, memory_iface_*): a width the interface leaves NULL is
// composed from the narrower ones; unclaimed byte lanes float high.
static uint32_t lisa_io_dev_read(const lisa_io_dev_t *d, uint32_t off, unsigned size) {
    return size == 1   ? memory_iface_read8(d->iface, d->dev, off, false)
           : size == 2 ? memory_iface_read16(d->iface, d->dev, off)
                       : memory_iface_read32(d->iface, d->dev, off);
}

static void lisa_io_dev_write(const lisa_io_dev_t *d, uint32_t off, unsigned size, uint32_t value) {
    if (size == 1)
        memory_iface_write8(d->iface, d->dev, off, (uint8_t)value);
    else if (size == 2)
        memory_iface_write16(d->iface, d->dev, off, (uint16_t)value);
    else
        memory_iface_write32(d->iface, d->dev, off, value);
}

// Dispatch an I/O-space read at physical I/O address `phys` (size bytes).
static uint32_t lisa_io_read(lisa_mmu_t *m, uint32_t phys, unsigned size) {
    // Control / video / status block ($E000-$FFFF).
    if (phys >= 0xE000) {
        if ((phys & 0xFFE0) == 0xE000) { // control strobes $E000-$E01F
            lisa_strobe(m, phys); // a long access is two word bus cycles → two strobes
            if (size == 4)
                lisa_strobe(m, phys + 2);
            return 0xFFFFFFFFu >> ((4 - size) * 8);
        }
        if (phys >= 0xF800) // Status Register ($F800/$F801)
            return lisa_status_byte(m);
        if (phys >= 0xF000) // Memory Error Address latch
            return lisa_mealtch_read(m, phys, size);
        // $E800-$EFFF Video Address Latch is write-only; reads float.
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    }
    // Registered peripheral device (VIA/SCC/floppy/Widget in later steps).
    for (int i = 0; i < m->io_count; i++) {
        lisa_io_dev_t *d = &m->io[i];
        if (phys >= d->base && phys < d->base + d->size) {
            return lisa_io_dev_read(d, phys - d->base, size);
        }
    }
    // Unmapped I/O outside the slot decodes (empty slots fault in
    // lisa_resolve): the on-board range floats and reads all-ones.
    LOG(4, "unclaimed I/O read $%04X size=%u", (unsigned)phys, size);
    return 0xFFFFFFFFu >> ((4 - size) * 8);
}

// Dispatch an I/O-space write at physical I/O address `phys`.
static void lisa_io_write(lisa_mmu_t *m, uint32_t phys, unsigned size, uint32_t value) {
    if (phys >= 0xE000) {
        if ((phys & 0xFFE0) == 0xE000) { // control strobes
            // A control strobe fires on the address decode of each bus cycle.  A
            // 68000 long access is two word bus cycles (phys, then phys+2), so a
            // MOVE.L to a strobe pair fires BOTH strobes — e.g. MacWorks' VBL
            // re-arm `MOVE.L D0,$FCE018` strobes VTIRDIS ($E018) then VTIRENB
            // ($E01A), net-enabling the video interrupt.  Modelling it as one
            // strobe left the video VBL stuck disabled.
            lisa_strobe(m, phys);
            if (size == 4)
                lisa_strobe(m, phys + 2);
            return;
        }
        if (phys >= 0xE800 && phys < 0xF000) { // Video Address Latch
            m->vidlatch = (uint8_t)value;
            return;
        }
        return; // status / mem-err latches are read-only
    }
    for (int i = 0; i < m->io_count; i++) {
        lisa_io_dev_t *d = &m->io[i];
        if (phys >= d->base && phys < d->base + d->size) {
            lisa_io_dev_write(d, phys - d->base, size, value);
            return;
        }
    }
    // Unmapped I/O write: dropped.
    LOG(4, "unclaimed I/O write $%04X size=%u value=$%X", (unsigned)phys, size, (unsigned)value);
}

// === Serial-number PROM ($00FE8000, map-land reads) =========================
//
// The boot ROM's RDSERN reads the machine serial number bit-serially from this
// special-I/O location, sampling bit 15 of each word over two 56-word blocks.
// We synthesise a valid stream: each 56-bit half begins with an 8-bit sync
// ($FF) followed by zero bits.  The ROM then extracts all-zero data nibbles;
// its checksum (Σbytes[0..23] + byte27 − 60 == 100·b24+10·b25+b26) reduces to
// the four sync nibbles (4×$0F = 60) cancelling the −60, i.e. 0 == 0, so it
// validates with no error.  (Modeling the real engraved serial would only
// change the displayed/stored number, not the boot outcome.)

#define LISA_SERIAL_HALF_BITS  56 // bits per block
#define LISA_SERIAL_TOTAL_BITS 112 // two blocks

// One serial-stream bit: sync (1) for the first 8 bits of each half, else 0.
static int lisa_serial_bit(uint32_t index) {
    return ((index % LISA_SERIAL_HALF_BITS) < 8) ? 1 : 0;
}

// Read of the serial PROM region: bit 15 of each returned word carries the
// next stream bit (RDSERN reads via MOVEM, sampling bit 15).
static uint32_t lisa_serial_read(lisa_mmu_t *m, unsigned size) {
    if (size == 4) {
        int hi = lisa_serial_bit(m->serial_ctr++ % LISA_SERIAL_TOTAL_BITS);
        int lo = lisa_serial_bit(m->serial_ctr++ % LISA_SERIAL_TOTAL_BITS);
        return ((uint32_t)hi << 31) | ((uint32_t)lo << 15);
    }
    int b = lisa_serial_bit(m->serial_ctr++ % LISA_SERIAL_TOTAL_BITS);
    return (uint32_t)b << 15; // word: bit 15
}

// True for reads the serial PROM services: a special-I/O segment's access
// with physical bit 15 set, out of START mode (where that window is the
// descriptor RAM).  The boot ROM's RDSERN reads it at $FE8000 in context 0,
// where segment 127 is special I/O; a context that maps the same logical
// address as memory reads its memory.
static bool lisa_is_serial(const lisa_mmu_t *m, const lisa_resolved_t *r) {
    return !m->start && r->route == L_ROM && r->serial;
}

// === Translation ===========================================================

// End of the expansion-slot decodes in I/O space: slots 1-3 each own a low
// and a high 8 KB decode in $0000-$BFFF (lisa.md, the I/O space map).
#define LISA_SLOT_IO_END 0xC000u

// True when a registered device answers physical I/O address `phys`.
static bool lisa_io_claimed(const lisa_mmu_t *m, uint32_t phys) {
    for (int i = 0; i < m->io_count; i++)
        if (phys >= m->io[i].base && phys < m->io[i].base + m->io[i].size)
            return true;
    return false;
}

// Name of an SLR access/space code, for the debugger.
static const char *lisa_acc_name(int acc) {
    switch (acc) {
    case ACC_MEM_RO_STK:
        return "ram-ro-stack";
    case ACC_MEM_RO:
        return "ram-ro";
    case ACC_MEM_RW_STK:
        return "ram-rw-stack";
    case ACC_MEM_RW:
        return "ram-rw";
    case ACC_IO:
        return "io";
    case ACC_SPECIAL:
        return "special";
    default:
        return "invalid";
    }
}

// Resolve a CPU logical access to a route + physical/descriptor coordinates.
// `x` and `trace` serve the debugger (lisa_mmu_debug_translate): when given,
// they receive the access the segment allows, how large a region resolves
// the same way, and the segment descriptor consulted.  Every other caller
// goes through lisa_resolve, which passes NULL and so compiles them away.
// `force_ctx` (0-3) reads that context's descriptors whatever the privilege
// and the latches (a debugger's question about another process); -1 is the
// hardware's choice: context 0 in supervisor mode, else the latch context.
static inline __attribute__((always_inline)) lisa_resolved_t lisa_resolve_traced(lisa_mmu_t *m, uint32_t addr,
                                                                                 bool supervisor, bool is_write,
                                                                                 int force_ctx, mmu_xlate_t *x,
                                                                                 mmu_trace_t *trace) {
    lisa_resolved_t r = {0};
    addr &= 0x00FFFFFF;
    int latch_ctx = (m->seg2 << 1) | m->seg1;

    // START mode, bit14=0 → special-I/O directly (MMU bypassed).
    if (m->start && !(addr & 0x4000)) {
        if (x) {
            x->via = "identity";
            x->access = (addr & 0x8000) ? "rw" : "ro"; // descriptor RAM, or the ROM
            x->span_bits = 14; // bit 14 alternates the bypass every 16 KB
        }
        if (addr & 0x8000) { // descriptor RAM (raw latch context)
            r.route = L_MMUREG;
            r.seg = (addr >> 17) & 0x7F;
            r.ctx = latch_ctx;
            r.reg_is_sor = (addr >> 3) & 1; // +8 = SOR, +0 = SLR
        } else {
            r.route = L_ROM;
            r.phys = addr & 0x3FFF; // 16 KB ROM
        }
        return r;
    }

    // Normal segment translation. Supervisor mode forces context 0.
    int ctx = force_ctx >= 0 ? force_ctx : supervisor ? 0 : latch_ctx;
    int seg = (addr >> 17) & 0x7F;
    uint32_t page = (addr >> 9) & 0xFF;
    uint32_t byte_off = addr & 0x1FF;
    uint16_t slr = m->slr[ctx][seg];
    int acc = (slr >> 8) & 0xF;
    uint32_t limit = slr & 0xFF;
    mmu_trace_step_t *ts = mmu_trace_step(trace, "segment");
    if (ts) {
        mmu_trace_str(ts, "name", "segment");
        mmu_trace_uint(ts, "index", (uint32_t)seg);
        mmu_trace_uint(ts, "context", (uint32_t)ctx);
        mmu_trace_hex(ts, "sor", m->sor[ctx][seg]);
        mmu_trace_hex(ts, "slr", slr);
        mmu_trace_str(ts, "type", lisa_acc_name(acc));
        mmu_trace_uint(ts, "page", page);
        mmu_trace_uint(ts, "limit", limit);
    }
    if (x) {
        x->via = "segment";
        x->span_bits = 9; // one 512-byte page
    }

    if (acc == ACC_INVALID || acc < ACC_MEM_RO_STK) {
        r.route = L_FAULT; // invalid / unprogrammed segment
        if (x)
            x->span_bits = m->start ? 14 : 17; // the whole segment, but for START's 16 KB bypass windows
        mmu_trace_str(ts, "reason", "invalid");
        mmu_trace_outcome(ts, "fault");
        return r;
    }

    bool is_mem = (acc & 0xC) == 0x4; // 01xx
    bool is_io = (acc == ACC_IO);
    bool is_special = (acc == ACC_SPECIAL);
    bool stack = is_mem && !(acc & 0x1); // bit0=0 → stack segment
    bool read_only = is_mem && !(acc & 0x2); // bit1=0 → read-only

    // Limit check.  The SLR low byte is the segment length encoded so the valid
    // page window pivots on the boundary page B = (limit ^ 0xFF) = 0xFF - limit:
    //   - Non-stack (grows up):   valid pages [0, B]      → page <= 0xFF - limit
    //   - Stack    (grows down):  valid pages [B, 0xFF]   → page >= 0xFF - limit
    // The boundary page B itself is valid in both senses (MEM pageend=B; STK
    // pagestart=B, pageend=255).  A stack with limit $00 (B=0xFF) therefore has
    // exactly the top page valid — which is where the Xenix boot loader relocates
    // and jumps (seg 122, SLR=400: page 0xFF).  The previous stack test
    // (page+limit >= 0x100) was one page too strict and faulted that jump.
    bool in_range;
    if (stack)
        in_range = (page + limit) >= 0xFF;
    else
        in_range = (page + limit) < 0x100;
    if (!in_range) {
        r.route = L_FAULT;
        mmu_trace_str(ts, "reason", "limit");
        mmu_trace_outcome(ts, "fault");
        return r;
    }
    if (is_write && read_only) {
        r.route = L_FAULT;
        return r;
    }

    uint32_t phys_page = (m->sor[ctx][seg] + page) & 0xFFF; // high nibble forced 0
    uint32_t phys = (phys_page << 9) | byte_off; // 21-bit physical
    if (x)
        x->access = (read_only || is_special) ? "ro" : "rw";

    if (is_mem) {
        r.route = L_RAM;
        r.phys = phys;
    } else if (is_io) {
        // An expansion slot with no card never answers: the CPU times out
        // after 30-300 us and takes a bus error (Lisa Hardware Manual 1983,
        // bus handshaking).  The boot ROM's RDSLOTS and the OS's EXISTS_CARD
        // both detect an empty slot by that bus error; a floating read of
        // $FF instead made the OS see a card with ID $FFF in every slot.
        r.route = (phys < LISA_SLOT_IO_END && !lisa_io_claimed(m, phys)) ? L_FAULT : L_IO;
        r.timeout = r.route == L_FAULT;
        r.phys = phys;
    } else if (is_special) {
        // Segment 127 (SOR=0) → boot ROM; offset is the low translated address.
        // The descriptor RAM is reached only via the START bit14=0 path above,
        // so map-land special-I/O resolves to ROM -- but for physical bit 15,
        // which selects the serial-number PROM (Lisa Hardware Manual 2.4).
        r.route = L_ROM;
        r.serial = (phys & 0x8000u) != 0;
        r.phys = phys & 0x3FFF;
    } else {
        r.route = L_FAULT;
    }
    if (r.route == L_FAULT) {
        mmu_trace_str(ts, "reason", is_io ? "empty slot" : "invalid");
        mmu_trace_outcome(ts, "fault");
    } else {
        mmu_trace_hex(ts, "phys", r.phys);
        mmu_trace_outcome(ts, "hit");
    }
    return r;
}

// The resolver every access path uses (no debugger outputs).
static lisa_resolved_t lisa_resolve(lisa_mmu_t *m, uint32_t addr, bool supervisor, bool is_write) {
    return lisa_resolve_traced(m, addr, supervisor, is_write, -1, NULL, NULL);
}

// The debugger's resolver: as lisa_resolve, in an explicit context when
// `ctx` is 0-3.
static lisa_resolved_t lisa_resolve_ctx(lisa_mmu_t *m, uint32_t addr, bool supervisor, bool is_write, int ctx) {
    return lisa_resolve_traced(m, addr, supervisor, is_write, ctx, NULL, NULL);
}

// Names of the physical spaces a route lands in.
static const char *const lisa_space_names[] = {[L_RAM] = "ram", [L_IO] = "io", [L_ROM] = "rom", [L_MMUREG] = "mmureg"};

void lisa_mmu_debug_translate(lisa_mmu_t *m, uint32_t addr, bool supervisor, int ctx, mmu_xlate_t *x,
                              mmu_trace_t *trace) {
    x->via = "segment";
    x->access = "rw";
    x->space = NULL;
    x->span_bits = 9;
    lisa_resolved_t r = lisa_resolve_traced(m, addr, supervisor, false, ctx, x, trace);
    x->valid = r.route != L_FAULT;
    x->phys = !x->valid ? addr : r.route == L_MMUREG ? (addr & 0x00FFFFFF) : r.phys;
    if (x->valid)
        x->space = lisa_space_names[r.route];
}

bool lisa_mmu_translate(lisa_mmu_t *m, uint32_t addr, bool supervisor, uint32_t *phys, const char **space) {
    if (!m)
        return false;
    lisa_resolved_t r = lisa_resolve(m, addr, supervisor, false);
    if (r.route == L_FAULT)
        return false;
    if (phys)
        *phys = r.route == L_MMUREG ? addr : r.phys;
    if (space)
        *space = lisa_space_names[r.route];
    return true;
}

// Latch a 68000 bus error for the faulting access (group-0 exception; not a
// PMMU descriptor retry, so the decoder skips the faulting instruction).  An
// empty slot's timeout also latches the Status Register's bus-timeout bit.
static void lisa_raise_bus_error(lisa_mmu_t *m, const lisa_resolved_t *r, uint32_t addr, bool is_read,
                                 bool supervisor) {
    if (r->timeout)
        m->bus_timeout = true;
    if (memory_bus_error_latch(addr, is_read, supervisor, 0))
        g_bus_error_is_pmmu = false;
}

// A big-endian value of `size` (1, 2 or 4) bytes at `p`.
static inline uint32_t lisa_load_be(const uint8_t *p, unsigned size) {
    return size == 1 ? *p : size == 2 ? LOAD_BE16(p) : LOAD_BE32(p);
}

// Read a big-endian value of `size` bytes from the boot ROM at byte offset.
static uint32_t lisa_rom_read(const lisa_mmu_t *m, uint32_t off, unsigned size) {
    off &= 0x3FFF;
    if (off + size <= m->rom_size)
        return lisa_load_be(m->rom + off, size);
    uint32_t v = 0; // wraps the 16 KB window, or runs past the image
    for (unsigned i = 0; i < size; i++) {
        uint32_t idx = (off + i) & 0x3FFF;
        v = (v << 8) | (idx < m->rom_size ? m->rom[idx] : 0xFF);
    }
    return v;
}

// Read a big-endian value from physical RAM, or all-ones if beyond installed
// RAM (matches floating-bus behaviour the ROM's memory sizing depends on).
// A read of a location carrying deliberately-bad parity (PARTST) latches the
// failing address and raises the level-7 parity NMI.
static uint32_t lisa_ram_read(lisa_mmu_t *m, uint32_t phys, unsigned size) {
    if (m->parity_detect && (phys >> 6) == m->bad_par_gran) {
        // Memory Error Address latch: A6-A20 of the failing address in bits
        // 1-15; bit 0 = 0, a CPU access (1 would be a video access).
        m->mealtch = (phys >> 5) & ~1u;
        m->hard_error = true;
        line_drive(&m->nmi, true); // parity NMI (level 7)
    }
    if (phys < m->ram_min || phys + size > m->ram_max) {
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    }
    return lisa_load_be(m->ram + (phys - m->ram_min), size);
}

// A plain store of `size` bytes into installed RAM (dropped outside it).
static void lisa_ram_store(lisa_mmu_t *m, uint32_t phys, unsigned size, uint32_t value) {
    if (phys < m->ram_min || phys + size > m->ram_max)
        return; // outside installed RAM: dropped
    uint8_t *p = m->ram + (phys - m->ram_min);
    if (size == 1)
        *p = (uint8_t)value;
    else if (size == 2)
        STORE_BE16(p, (uint16_t)value);
    else
        STORE_BE32(p, value);
}

static void lisa_ram_write(lisa_mmu_t *m, uint32_t phys, unsigned size, uint32_t value) {
    // Write-wrong-parity mode marks this 64-byte granule (the latch's
    // resolution) bad; a normal write restores good parity.
    if (m->wwp_on)
        m->bad_par_gran = phys >> 6;
    else if ((phys >> 6) == m->bad_par_gran)
        m->bad_par_gran = 0xFFFFFFFFu;
    lisa_ram_store(m, phys, size, value);
}

// === Absolute cursor positioning (mouse.move ... "global") =================
//
// The LisaOS keeps the live on-screen cursor position in two word globals in the
// OS globals block: $CC00F0 = X (horizontal pixel) and $CC00F2 = Y (vertical
// pixel).  They are written by the cursor tracker (rev-H LOS 3.1 routine at
// $520DA2/$520DA8) in SUPERVISOR mode — i.e. context 0 — and re-asserted on every
// VBL, so a supervisor read always returns the live cursor.  (These were found by
// instrumenting the writes that track injected COPS deltas; the $486/$488 globals
// some references cite are a different, stale copy in our model and never move.)  The COPS
// "warp" closed loop reads these and emits corrective deltas to reach a target.
#define LISA_CURSOR_X_ADDR 0x00CC00F0u
#define LISA_CURSOR_Y_ADDR 0x00CC00F2u

// Read the live LisaOS cursor X/Y in supervisor context.  Returns false if the
// globals block is not currently mapped (e.g. before the OS is up).  `ctx` is
// accepted for API compatibility but ignored — the cursor lives in supervisor
// (context 0) space.
// Under MacWorks the cursor is the Macintosh's: the low-memory global Mouse
// ($830, a QuickDraw Point: v then h), in the flat map MacWorks sets up in
// context 0.  The LOS globals above mean nothing there, which is why the
// "global" mouse move did nothing under MacWorks.
#define MAC_MOUSE_V_ADDR 0x00000830u
#define MAC_MOUSE_H_ADDR 0x00000832u

bool lisa_mmu_runs_macworks(void) {
    lisa_mmu_t *m = g_lisa_mmu;
    if (!m || m->start)
        return false;
    // ROMBase ($2AE) points at the Macintosh ROM image MacWorks loads into
    // RAM, above $400000, and the line-A vector ($28) leads into it.  Under
    // LOS and Xenix neither holds.
    lisa_resolved_t rb = lisa_resolve(m, 0x2AE, true, false);
    lisa_resolved_t va = lisa_resolve(m, 0x28, true, false);
    if (rb.route != L_RAM || va.route != L_RAM)
        return false;
    uint32_t rom_base = lisa_mmu_debug_read_phys(rb.phys, 4, NULL) & 0x00FFFFFFu;
    uint32_t line_a = lisa_mmu_debug_read_phys(va.phys, 4, NULL) & 0x00FFFFFFu;
    return rom_base >= 0x400000u && rom_base < 0xF00000u && line_a - rom_base < 0x80000u;
}

bool lisa_mmu_get_cursor(int ctx, int *x, int *y) {
    (void)ctx;
    lisa_mmu_t *m = g_lisa_mmu;
    if (!m)
        return false;
    bool mac = lisa_mmu_runs_macworks();
    lisa_resolved_t rx = lisa_resolve(m, mac ? MAC_MOUSE_H_ADDR : LISA_CURSOR_X_ADDR, /*supervisor=*/true, false);
    lisa_resolved_t ry = lisa_resolve(m, mac ? MAC_MOUSE_V_ADDR : LISA_CURSOR_Y_ADDR, /*supervisor=*/true, false);
    if (rx.route != L_RAM || ry.route != L_RAM)
        return false;
    if (x)
        *x = (int)(int16_t)lisa_ram_read(m, rx.phys, 2);
    if (y)
        *y = (int)(int16_t)lisa_ram_read(m, ry.phys, 2);
    return true;
}

// 12-bit descriptor register read (word-sized on real hardware).
static uint16_t lisa_mmureg_read(const lisa_mmu_t *m, const lisa_resolved_t *r) {
    uint16_t v = r->reg_is_sor ? m->sor[r->ctx][r->seg] : m->slr[r->ctx][r->seg];
    return v & 0x0FFF;
}

static void lisa_mmureg_write(lisa_mmu_t *m, const lisa_resolved_t *r, uint16_t value) {
    if (r->reg_is_sor)
        m->sor[r->ctx][r->seg] = value & 0x0FFF;
    else
        m->slr[r->ctx][r->seg] = value & 0x0FFF;
}

// === CPU slow-path delegates ===============================================

// Fire a memory logpoint (debug.logpoints --read/--write) for a CPU access.
// The Lisa CPU path bypasses the generic memory.c slow path (memory.c routes
// everything here when g_lisa_mmu != NULL), so the logpoint hook is invoked
// here instead.  Gated on the per-(logical-)page refcount the install path
// maintains, so it costs one array lookup per access when no logpoint is set
// and nothing more.  (Like the generic path, this only sees CPU accesses, not
// the device engines' own writes — there are none on the Lisa.)
//
// A physical-space logpoint or watchpoint bumps the physical page count
// instead, and on the Lisa only main memory has physical addresses: an
// access that resolved to RAM is checked against its physical page too
// (`r`), so a physical watch fires whichever context or alias reached it.
// (This used to look at the logical page alone, so physical logpoints
// never fired on the Lisa.)  The hook recomputes the physical address
// itself (debug.c, through lisa_mmu_translate).
static inline void lisa_logpoint_notify(uint32_t addr, unsigned size, uint32_t value, bool is_write,
                                        const lisa_resolved_t *r) {
    if (!g_mem_logpoint_hook)
        return;
    uint32_t page = (addr & 0x00FFFFFFu) >> MEM_PAGE_SHIFT;
    bool logical = g_mem_logpoint_page_count && page < g_page_count && g_mem_logpoint_page_count[page];
    uint32_t ppage = r->phys >> MEM_PAGE_SHIFT;
    bool physical = r->route == L_RAM && g_mem_logpoint_phys_page_count && ppage < g_page_count &&
                    g_mem_logpoint_phys_page_count[ppage];
    if (logical || physical)
        g_mem_logpoint_hook(addr, size, value, is_write);
}

static uint32_t lisa_read(uint32_t addr, unsigned size, bool supervisor) {
    lisa_mmu_t *m = g_lisa_mmu;
    // A 68000 long is two word bus cycles, each through the MMU: one whose
    // second word lies in the next 512-byte page is translated (and
    // limit-checked) twice.  A fault on the first word ends the access.
    if (size == 4 && (addr & 0x1FFu) > 0x1FCu) {
        uint32_t hi = lisa_read(addr, 2, supervisor);
        if (g_bus_error_pending)
            return 0xFFFFFFFFu;
        return (hi << 16) | lisa_read(addr + 2, 2, supervisor);
    }
    lisa_resolved_t r = lisa_resolve(m, addr, supervisor, false);
    uint32_t v;
    switch (r.route) {
    case L_RAM:
        v = lisa_ram_read(m, r.phys, size);
        break;
    case L_ROM:
        if (__builtin_expect(lisa_is_serial(m, &r), 0))
            return lisa_serial_read(m, size); // serial-number PROM bit-stream
        v = lisa_rom_read(m, r.phys, size);
        break;
    case L_IO:
        v = lisa_io_read(m, r.phys, size);
        break;
    case L_MMUREG:
        v = lisa_mmureg_read(m, &r);
        break;
    case L_FAULT:
    default:
        lisa_raise_bus_error(m, &r, addr, true, supervisor);
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    }
    lisa_logpoint_notify(addr, size, v, false, &r);
    return v;
}

static void lisa_write(uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    lisa_mmu_t *m = g_lisa_mmu;
    if (size == 4 && (addr & 0x1FFu) > 0x1FCu) { // two word cycles across a page (lisa_read)
        lisa_write(addr, 2, supervisor, value >> 16);
        if (!g_bus_error_pending)
            lisa_write(addr + 2, 2, supervisor, value & 0xFFFFu);
        return;
    }
    lisa_resolved_t r = lisa_resolve(m, addr, supervisor, true);
    switch (r.route) {
    case L_RAM:
        lisa_ram_write(m, r.phys, size, value);
        break;
    case L_IO:
        lisa_io_write(m, r.phys, size, value);
        break;
    case L_MMUREG:
        lisa_mmureg_write(m, &r, (uint16_t)value);
        break;
    case L_ROM:
        return; // writes to ROM space are ignored
    case L_FAULT:
    default:
        lisa_raise_bus_error(m, &r, addr, false, supervisor);
        return;
    }
    lisa_logpoint_notify(addr, size, value, true, &r);
}

uint8_t lisa_mmu_read8(uint32_t addr, bool supervisor) {
    return (uint8_t)lisa_read(addr, 1, supervisor);
}
uint16_t lisa_mmu_read16(uint32_t addr, bool supervisor) {
    return (uint16_t)lisa_read(addr, 2, supervisor);
}
uint32_t lisa_mmu_read32(uint32_t addr, bool supervisor) {
    return lisa_read(addr, 4, supervisor);
}
void lisa_mmu_write8(uint32_t addr, bool supervisor, uint8_t value) {
    lisa_write(addr, 1, supervisor, value);
}
void lisa_mmu_write16(uint32_t addr, bool supervisor, uint16_t value) {
    lisa_write(addr, 2, supervisor, value);
}
void lisa_mmu_write32(uint32_t addr, bool supervisor, uint32_t value) {
    lisa_write(addr, 4, supervisor, value);
}

// The debugger's current view (lisa_mmu.h); LISA_VIEW_CPU unless a method
// that takes a context or a space is inside its reads.
static int g_lisa_debug_view = LISA_VIEW_CPU;

int lisa_mmu_debug_view_set(int view) {
    int prev = g_lisa_debug_view;
    g_lisa_debug_view = view;
    return prev;
}

uint32_t lisa_mmu_debug_read_phys(uint32_t phys, unsigned size, bool *ok) {
    lisa_mmu_t *m = g_lisa_mmu;
    bool in_ram = m && phys >= m->ram_min && phys + size <= m->ram_max;
    if (ok)
        *ok = in_ram;
    if (!in_ram)
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    return lisa_load_be(m->ram + (phys - m->ram_min), size); // no parity side effects: not a bus cycle
}

// An inspection of the I/O space: a registered device that can be inspected
// (its interface has peek_uint8) answers byte by byte, with none of a read's
// side effects; everything else -- the strobes, the latches, a device with no
// peek -- reads all-ones, as a debugger read always has.
static uint32_t lisa_io_peek(lisa_mmu_t *m, uint32_t phys, unsigned size) {
    if (phys < 0xE000) {
        for (int i = 0; i < m->io_count; i++) {
            const lisa_io_dev_t *d = &m->io[i];
            if (phys >= d->base && phys + size <= d->base + d->size && d->iface->peek_uint8) {
                uint32_t v = 0;
                for (unsigned b = 0; b < size; b++)
                    v = (v << 8) | d->iface->peek_uint8(d->dev, phys - d->base + b);
                return v;
            }
        }
    }
    return 0xFFFFFFFFu >> ((4 - size) * 8);
}

uint32_t lisa_mmu_debug_read(uint32_t addr, unsigned size, bool supervisor) {
    lisa_mmu_t *m = g_lisa_mmu;
    if (!m)
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    if (g_lisa_debug_view == LISA_VIEW_PHYSICAL)
        return lisa_mmu_debug_read_phys(addr & 0x00FFFFFFu, size, NULL);
    lisa_resolved_t r = lisa_resolve_ctx(m, addr, supervisor, false, g_lisa_debug_view);
    switch (r.route) {
    case L_RAM:
        return lisa_mmu_debug_read_phys(r.phys, size, NULL);
    case L_ROM:
        return lisa_rom_read(m, r.phys, size);
    case L_MMUREG:
        return lisa_mmureg_read(m, &r);
    case L_IO:
        return lisa_io_peek(m, r.phys, size); // an inspection: no side effects
    case L_FAULT:
    default:
        return 0xFFFFFFFFu >> ((4 - size) * 8);
    }
}

bool lisa_mmu_debug_write(uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    lisa_mmu_t *m = g_lisa_mmu;
    if (!m)
        return false;
    lisa_resolved_t r = lisa_resolve(m, addr, supervisor, true);
    if (r.route != L_RAM)
        return false; // only RAM is poke-able without side effects
    lisa_ram_store(m, r.phys, size, value); // a plain store: no parity bookkeeping
    return true;
}

// === The memory map's translation (mem_translate_if_t) ======================
//
// The segment MMU owns the bus: every access the fast path misses, and the
// debugger's reads and writes, come here.  The functions above work on
// g_lisa_mmu, the selected map's MMU, which the `selected` hook keeps.

// mem_translate_if_t.translate: main memory has the physical address the
// debugger reads; the I/O, ROM and descriptor spaces have none.
static bool lisa_xif_translate(void *ctx, uint32_t logical, bool supervisor, bool fetch, uint32_t *phys,
                               const char **space) {
    (void)fetch; // the segment MMU makes no instruction/data distinction
    const char *s = NULL;
    uint32_t p = logical;
    bool ok = lisa_mmu_translate(ctx, logical, supervisor, &p, &s);
    *phys = ok ? p : logical;
    if (space)
        *space = (s && strcmp(s, "ram") == 0) ? NULL : s;
    return ok;
}

// mem_translate_if_t.selected: the functions above find the MMU of the
// selected map through g_lisa_mmu.
static void lisa_xif_selected(void *ctx, bool selected) {
    if (selected)
        g_lisa_mmu = ctx;
    else if (g_lisa_mmu == ctx)
        g_lisa_mmu = NULL;
}

// The bus the MMU owns (mem_bus_owner_t), over the size-generic paths above.
static uint32_t lisa_bus_read(void *ctx, uint32_t addr, unsigned size, bool supervisor) {
    (void)ctx;
    return lisa_read(addr, size, supervisor);
}
static void lisa_bus_write(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    (void)ctx;
    lisa_write(addr, size, supervisor, value);
}
static uint32_t lisa_bus_debug_read(void *ctx, uint32_t addr, unsigned size, bool supervisor) {
    (void)ctx;
    return lisa_mmu_debug_read(addr, size, supervisor);
}
static bool lisa_bus_debug_write(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    (void)ctx;
    return lisa_mmu_debug_write(addr, size, supervisor, value);
}
static uint32_t lisa_bus_debug_read_phys(void *ctx, uint32_t phys, unsigned size, bool *ok) {
    (void)ctx;
    return lisa_mmu_debug_read_phys(phys, size, ok);
}
static const mem_bus_owner_t lisa_bus = {.read = lisa_bus_read,
                                         .write = lisa_bus_write,
                                         .debug_read = lisa_bus_debug_read,
                                         .debug_write = lisa_bus_debug_write,
                                         .debug_read_phys = lisa_bus_debug_read_phys};

// mem_translate_if_t.debug_view: the view the debugger's reads go through
// (the memory map's MEM_VIEW_* and the context numbers, as the Lisa's views).
static int lisa_xif_debug_view(void *ctx, int view) {
    (void)ctx;
    int lisa = view == MEM_VIEW_PHYSICAL ? LISA_VIEW_PHYSICAL : view == MEM_VIEW_CPU ? LISA_VIEW_CPU : view;
    int prev = lisa_mmu_debug_view_set(lisa);
    return prev == LISA_VIEW_PHYSICAL ? MEM_VIEW_PHYSICAL : prev == LISA_VIEW_CPU ? MEM_VIEW_CPU : prev;
}

// mem_translate_if_t.mac_world: the Macintosh system runs only under MacWorks.
static bool lisa_xif_mac_world(void *ctx) {
    (void)ctx;
    return lisa_mmu_runs_macworks();
}

// The Lisa MMU's translation as the memory map carries it.
static mem_translate_if_t lisa_translate_if(lisa_mmu_t *m) {
    return (mem_translate_if_t){.ctx = m,
                                .translate = lisa_xif_translate,
                                .debug_view = lisa_xif_debug_view,
                                .mac_world = lisa_xif_mac_world,
                                .selected = lisa_xif_selected,
                                .bus = &lisa_bus,
                                .flags = MEM_XLATE_NO_PREDECODE};
}

// === Object model: machine.board.mmu on the Lisa ============================
//
// The segment MMU is real hardware with its own translation; before this node
// it had no object at all and the debugger showed every address as mapped to
// itself.  translate/peek have the same signatures and result shapes as every
// other MMU kind's.

// Instance data: the lisa_mmu_t.
static lisa_mmu_t *lisa_mmu_from(struct object *self) {
    return (lisa_mmu_t *)object_data(self);
}

// Read `start`: the power-on START/SETUP latch (translation bypassed).
static value_t lisa_attr_start(struct object *self, const member_t *mb) {
    (void)mb;
    lisa_mmu_t *m = lisa_mmu_from(self);
    return m ? val_bool(m->start) : val_err("mmu not present");
}

// Read `context`: the user context the SEG1/SEG2 latches select (0-3).
static value_t lisa_attr_context(struct object *self, const member_t *mb) {
    (void)mb;
    lisa_mmu_t *m = lisa_mmu_from(self);
    return m ? val_int((m->seg2 << 1) | m->seg1) : val_err("mmu not present");
}

// What the Lisa's debugger translation reads: the MMU, and the context the
// caller named (LISA_CTX_CPU when it named none).
typedef struct {
    lisa_mmu_t *m;
    int ctx;
} lisa_xlate_ctx_t;

// The Lisa's debugger translation (debug_mmu_xlate_fn).  `fetch` is
// accepted for the uniform signature; the segment MMU makes no
// instruction/data distinction.
static void lisa_xlate(void *ctx, uint32_t addr, bool supervisor, bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    (void)fetch;
    const lisa_xlate_ctx_t *c = (const lisa_xlate_ctx_t *)ctx;
    lisa_mmu_debug_translate(c->m, addr, supervisor, c->ctx, out, trace);
}

// Read an optional `context` argument at argv[idx]: 0-3, or LISA_CTX_CPU
// when omitted.  False (with *err set) for any other number.
static bool lisa_parse_context(int argc, const value_t *argv, int idx, int *ctx, value_t *err) {
    *ctx = LISA_CTX_CPU;
    if (argc <= idx || argv[idx].kind == VK_NONE)
        return true;
    if (argv[idx].kind != VK_UINT || argv[idx].u > 3) {
        *err = val_err("context must be 0-3 (0 is the operating system's)");
        return false;
    }
    *ctx = (int)argv[idx].u;
    return true;
}

// translate(addr, [supervisor], [fetch], [context]) -> {phys, valid, via,
// access, space}: "segment" (or "identity" for the START-mode bypass), and
// which physical space the address lands in.  `context` names the
// descriptor set to read; omitted, it is the one the CPU uses now.
static value_t lisa_method_translate(struct object *self, const member_t *mb, int argc, const value_t *argv) {
    (void)mb;
    lisa_xlate_ctx_t c = {lisa_mmu_from(self), LISA_CTX_CPU};
    value_t err;
    if (!c.m)
        return val_err("mmu not present");
    if (!lisa_parse_context(argc, argv, DEBUG_MMU_XLATE_NARGS, &c.ctx, &err))
        return err;
    return debug_mmu_translate(lisa_xlate, &c, debug_cpu_is_supervisor(), argc, argv);
}

// walk(addr, [supervisor], [fetch], [context]) -> translate's map plus the
// one step the segment MMU takes: the segment descriptor (SOR/SLR) of the
// context.
static value_t lisa_method_walk(struct object *self, const member_t *mb, int argc, const value_t *argv) {
    (void)mb;
    lisa_xlate_ctx_t c = {lisa_mmu_from(self), LISA_CTX_CPU};
    value_t err;
    if (!c.m)
        return val_err("mmu not present");
    if (!lisa_parse_context(argc, argv, DEBUG_MMU_XLATE_NARGS, &c.ctx, &err))
        return err;
    return debug_mmu_walk(lisa_xlate, &c, debug_cpu_is_supervisor(), argc, argv);
}

// map([start], [end], [supervisor], [fetch], [limit], [context]) over the
// 24-bit logical space, at 512-byte page granularity.
static value_t lisa_method_map(struct object *self, const member_t *mb, int argc, const value_t *argv) {
    (void)mb;
    lisa_xlate_ctx_t c = {lisa_mmu_from(self), LISA_CTX_CPU};
    value_t err;
    if (!c.m)
        return val_err("mmu not present");
    if (!lisa_parse_context(argc, argv, DEBUG_MMU_MAP_NARGS, &c.ctx, &err))
        return err;
    return debug_mmu_map(lisa_xlate, &c, debug_cpu_is_supervisor(), 1ull << 24, 9, argc, argv);
}

// descriptor(segment, [count], [context]) -> the segment descriptors, which
// live in the MMU's own descriptor RAM rather than in memory: each one's
// SOR (origin) and SLR (limit and access), decoded.  `context` defaults to
// the one the SEG1/SEG2 latches select.
static value_t lisa_method_descriptor(struct object *self, const member_t *mb, int argc, const value_t *argv) {
    (void)mb;
    lisa_mmu_t *m = lisa_mmu_from(self);
    if (!m)
        return val_err("mmu not present");
    uint64_t first = argv[0].u;
    if (first > 127)
        return val_err("descriptor: segment must be 0-127");
    int ctx = (argc > 2 && argv[2].kind == VK_UINT) ? (int)argv[2].u : ((m->seg2 << 1) | m->seg1);
    if (ctx < 0 || ctx > 3)
        return val_err("descriptor: context must be 0-3");
    uint32_t count = debug_mmu_desc_count(argc, argv);
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t seg = (uint32_t)first; seg < 128 && seg < first + count; seg++) {
        uint16_t sor = m->sor[ctx][seg];
        uint16_t slr = m->slr[ctx][seg];
        int acc = (slr >> 8) & 0xF;
        bool valid = !(acc == ACC_INVALID || acc < ACC_MEM_RO_STK);
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "segment", val_uint(4, seg));
        val_map_put(b, "context", val_uint(4, (uint32_t)ctx));
        debug_mmu_put_hex(b, "base", seg << 17);
        debug_mmu_put_hex(b, "sor", sor);
        debug_mmu_put_hex(b, "slr", slr);
        val_map_put(b, "type", val_str(lisa_acc_name(acc)));
        if (valid) {
            uint32_t limit = slr & 0xFF;
            bool stack = (acc & 0xC) == 0x4 && !(acc & 0x1);
            val_map_put(b, "limit", val_uint(4, limit));
            if ((acc & 0xC) == 0x4) { // memory segments carry the stack and read-only bits
                debug_mmu_put_bool(b, "stack", stack);
                debug_mmu_put_bool(b, "ro", !(acc & 0x2));
            }
            debug_mmu_put_hex(b, "phys", (uint32_t)(sor & 0xFFF) << 9); // physical page 0 of the segment
            // The valid pages the limit decodes to (lisa_resolve_traced): [0, B]
            // growing up, [B, 255] for a stack, B = $FF - limit.
            uint32_t boundary = 0xFF - limit;
            val_map_put(b, "first_page", val_uint(4, stack ? boundary : 0));
            val_map_put(b, "pages", val_uint(4, stack ? 256 - boundary : boundary + 1));
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// One peek read (debug_mmu_read_fn): "logical" through the segments of the
// context the caller named (LISA_CTX_CPU: the CPU's own); "physical" reads
// main memory by its physical address -- the RAM address a segment's origin
// selects (the I/O and ROM spaces have no physical name here: reach them
// through their segments).
static value_t lisa_peek_read(void *ctx, uint32_t addr, unsigned size, bool physical, uint32_t *out) {
    const lisa_xlate_ctx_t *c = (const lisa_xlate_ctx_t *)ctx;
    if (physical) {
        bool ok;
        if (c->ctx != LISA_CTX_CPU)
            return val_err("peek: a physical read takes no context");
        *out = lisa_mmu_debug_read_phys(addr, size, &ok);
        if (!ok)
            return val_err("peek: $%X is not in installed RAM", (unsigned)addr);
        return val_none();
    }
    int prev = lisa_mmu_debug_view_set(c->ctx);
    *out = lisa_mmu_debug_read(addr, size, debug_cpu_is_supervisor());
    lisa_mmu_debug_view_set(prev);
    return val_none();
}

// peek(addr, [size], [space], [context]) -> the value, big-endian
// (debug_mmu_peek), in any context or physically.
static value_t lisa_method_peek(struct object *self, const member_t *mb, int argc, const value_t *argv) {
    (void)mb;
    if (!lisa_mmu_from(self))
        return val_err("mmu not present");
    lisa_xlate_ctx_t c = {lisa_mmu_from(self), LISA_CTX_CPU};
    value_t err;
    if (!lisa_parse_context(argc, argv, DEBUG_MMU_PEEK_NARGS, &c.ctx, &err))
        return err;
    return debug_mmu_peek(lisa_peek_read, &c, argc, argv);
}

// The `context` argument translate, walk, map and peek take after the
// arguments every MMU kind shares.
#define LISA_CONTEXT_ARG_DECL                                                                                          \
    {.name = "context",                                                                                                \
     .kind = VK_UINT,                                                                                                  \
     .validation_flags = OBJ_ARG_OPTIONAL,                                                                             \
     .doc = "read this context's segments (0-3; 0 is the operating system's), whatever `supervisor` says",             \
     .default_doc = "the CPU's: 0 in supervisor mode, else the one the SEG1/SEG2 latches select"}
static const arg_decl_t lisa_xlate_args[] = {DEBUG_MMU_XLATE_ARG_DECLS, LISA_CONTEXT_ARG_DECL};
static const arg_decl_t lisa_map_args[] = {DEBUG_MMU_MAP_ARG_DECLS, LISA_CONTEXT_ARG_DECL};

static const arg_decl_t lisa_desc_args[] = {
    {.name = "segment", .kind = VK_UINT, .doc = "first segment number (0-127; logical address bits 23-17)"},
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &debug_mmu_desc_count_default,
     .doc = "how many consecutive segments"},
    {.name = "context",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "the context's descriptor set (0-3; supervisor mode uses 0)",
     .default_doc = "the context the SEG1/SEG2 latches select"},
};
static const arg_decl_t lisa_peek_args[DEBUG_MMU_PEEK_NARGS + 1] = {
    DEBUG_MMU_PEEK_ARG_DECLS("logical address", "\"logical\", or \"physical\": main memory (RAM) by physical address"),
    LISA_CONTEXT_ARG_DECL};

static const member_t lisa_mmu_members[] = {
    {.kind = MK_ATTR,
     .name = "start",
     .doc = "START/SETUP latch: set at power-on, translation bypassed while set",
     .attr = {.type = VK_BOOL, .get = lisa_attr_start}},
    {.kind = MK_ATTR,
     .name = "context",
     .doc = "User context selected by the SEG1/SEG2 latches (0-3); supervisor mode always uses 0",
     .attr = {.type = VK_INT, .get = lisa_attr_context}},
    {.kind = MK_METHOD,
     .name = "translate",
     .examples = EXAMPLES("machine.board.mmu.translate 0x20000", "machine.board.mmu.translate 0x20000 context=1"),
     .doc = "Translate an address, side-effect-free (same shape on every MMU kind, plus the segment space)",
     .method = {.result_doc = "{phys, valid, via, access, space}",
                .args = lisa_xlate_args,
                .nargs = DEBUG_MMU_XLATE_NARGS + 1,
                .result = VK_MAP,
                .fn = lisa_method_translate}},
    {.kind = MK_METHOD,
     .name = "walk",
     .examples = EXAMPLES("machine.board.mmu.walk 0x20000", "machine.board.mmu.walk 0x20000 context=3"),
     .doc = "Translate an address and show the segment descriptor it went through",
     .method = {.result_doc = "{phys, valid, via, access, space, steps: [{step, outcome, ...}]}",
                .args = lisa_xlate_args,
                .nargs = DEBUG_MMU_XLATE_NARGS + 1,
                .result = VK_MAP,
                .fn = lisa_method_walk}},
    {.kind = MK_METHOD,
     .name = "map",
     .examples =
         EXAMPLES("machine.board.mmu.map", "machine.board.mmu.map supervisor=false", "machine.board.mmu.map context=2"),
     .doc = "List the mapped address ranges: runs that translate linearly with the same via, access and space",
     .method = {.result_doc = "[{start, size, phys, via, access, space}]",
                .args = lisa_map_args,
                .nargs = DEBUG_MMU_MAP_NARGS + 1,
                .result = VK_LIST,
                .fn = lisa_method_map}},
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.board.mmu.descriptor 0 4", "machine.board.mmu.descriptor 127 1 0"),
     .doc = "Decode segment descriptors (SOR/SLR) from the MMU's descriptor RAM",
     .method = {.result_doc =
                    "[{segment, context, base, sor, slr, type, limit?, stack?, ro?, phys?, first_page?, pages?}]",
                .args = lisa_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = lisa_method_descriptor}},
    {.kind = MK_METHOD,
     .name = "peek",
     .examples = EXAMPLES("machine.board.mmu.peek 0x20000", "machine.board.mmu.peek 0x20000 4 context=1",
     "machine.board.mmu.peek 0x1c0a00 4 physical"),
     .doc = "Read memory through the segment MMU (in any context) or physically; side-effect-free",
     .method = {.args = lisa_peek_args, .nargs = DEBUG_MMU_PEEK_NARGS + 1, .result = VK_UINT, .fn = lisa_method_peek}},
};

// The MMU's block: descriptor RAM and latches, saved and loaded over the MMU
// as built.
static void lisa_mmu_life_save(void *self, checkpoint_t *cp) {
    lisa_mmu_checkpoint((lisa_mmu_t *)self, cp);
}
static void lisa_mmu_life_load(void *self, checkpoint_t *cp) {
    lisa_mmu_checkpoint_restore((lisa_mmu_t *)self, cp);
}
static bool lisa_mmu_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)path, (void)facts;
    return lisa_mmu_checkpoint_check(cp);
}
// Power-on: the START latch comes back set, which is how the 68000's vector
// fetch reaches the boot ROM, and the descriptor RAM loses its contents --
// without that the ROM's warm-start check (segment 126 still reading $x901)
// would take the reset path into the ROM monitor instead of a cold start.  A
// reset touches neither (Lisa Hardware Reference Manual §2.3.3, §4.7.2).
static void lisa_mmu_life_power_on(void *self) {
    lisa_mmu_power_on((lisa_mmu_t *)self);
}
static const object_life_t lisa_mmu_life = {.save = lisa_mmu_life_save,
                                            .load = lisa_mmu_life_load,
                                            .power_on = lisa_mmu_life_power_on,
                                            .check = lisa_mmu_life_check};

// Built by the engine (machine_build.h): the MMU over the flat RAM and ROM
// the memory map allocated (ROM already in place), installed as the memory
// map's translation authority and clocked by the scheduler for its retrace
// bit.  The board connects its I/O devices and its interrupts.
static void *lisa_mmu_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    const lisa_mmu_params_t *p = params;
    memory_map_t *mem = cfg->memory_map;
    lisa_mmu_t *m = lisa_mmu_init(ram_native_pointer(mem, 0), memory_ram_size(mem), (uint8_t *)memory_rom_bytes(mem),
                                  memory_rom_size(mem), p->ram_high);
    if (!m)
        return NULL;
    mem_translate_if_t xif = lisa_translate_if(m);
    memory_map_set_translate(mem, &xif); // the map's translation, and the bus it owns
    lisa_mmu_set_clock(m, cfg->scheduler); // cycle source for the retrace status bit
    return m;
}
static void lisa_mmu_build_destroy(void *state, struct config *cfg) {
    if (cfg->memory_map)
        memory_map_set_translate(cfg->memory_map, NULL);
    lisa_mmu_delete(state);
}
// The Lisa MMU's entry
static const param_field_t lisa_mmu_fields[] = {
    PARAM_FIELD(lisa_mmu_params_t, ram_high, PARAM_BOOL, "ram_high"),
};
static const object_build_ops_t lisa_mmu_build = {.fields = lisa_mmu_fields,
                                                  .n_fields = sizeof lisa_mmu_fields / sizeof lisa_mmu_fields[0],
                                                  .construct = lisa_mmu_build_construct,
                                                  .destroy = lisa_mmu_build_destroy};

const class_desc_t lisa_mmu_class = {
    .build = &lisa_mmu_build,
    .params_size = sizeof(lisa_mmu_params_t),
    .life = &lisa_mmu_life,
    .name = "lisa_mmu",
    .doc = "The Lisa's segment MMU: setup latch, context; translate, walk, map, descriptor and peek",
    .members = lisa_mmu_members,
    .n_members = sizeof(lisa_mmu_members) / sizeof(lisa_mmu_members[0]),
};
