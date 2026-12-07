// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// bart.c
// BART — the NuBus '90 bridge on the Power Macintosh 7100/8100 (on the 6100
// it lives on an optional PDS adapter card, which this model does not
// offer, so the 6100 presents "no BART" and the ROM's probe finds it).
//
// Software sees three things, and only three:
//
//   1. a handful of byte-wide control registers at $F0000000 — a NuBus
//      /RESET pulse, a wait-state bit, the "disable slot $E" latch the ROM
//      writes on every 7100/8100 boot, an ID longword, and one burst-enable
//      byte per slot;
//   2. the address windows BART decodes — standard slot space
//      $Fs000000-$FsFFFFFF and super slot space $s0000000-$sFFFFFFF for
//      slots $B..$E.  The three CONNECTORS are $C/$D/$E (pm8100.c); $B is
//      decoded but unpopulated, so an access there faults like any other
//      empty slot;
//   3. the FAULT semantics, which are the whole game: an access BART
//      claims but nothing answers terminates with a recoverable transfer
//      error.  The Slot Manager reads declaration ROMs "under a bus-error
//      catcher inside the 68k emulator" and records an empty slot from the
//      fault; a machine with no BART at all faults the presence probe
//      (`tst.b $F0000000`) and clears its BARTExists flag.  Returning $FF
//      instead would make every empty slot look like a broken card.
//
// Everything else about a slot interrupt is AMIC's: each connector's /NMRQ
// runs straight to an AMIC pin, and the Slot Manager reads the flags from
// the pseudo-VIA2 slot bank (amic.c).  BART is not in that path — see
// pdm_bart_slot_irq below, which forwards to AMIC for exactly that
// reason.
//
// Register truth: the shipping 1994-03 ROM (NuBusReset, SlotBlockXferCtl),
// Apple, "Power Macintosh Computers" Developer Note (1994), and the
// Macintosh 8100 schematics (051-0333 rev A, sheets 22-23).  Bus behavior:
// Apple, "Designing Cards and Drivers for the Macintosh Family", 3rd ed.,
// ch. 7-8.

#include "pdm.h"

#include "checkpoint.h"
#include "log.h"
#include "machine_build.h"
#include "nubus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("bart");

// Register-file offsets from $F0000000 (byte-wide unless noted).
#define BART_REG_RESET  0x00u // write $80 = pulse NuBus /RESET (~1 ms)
#define BART_REG_SLOW   0x01u // bit 0 adds wait states; never written by the ROM
#define BART_REG_ID     0x08u // longword read; first-rev silicon returns $43184000
#define BART_REG_SLOT_E 0x11u // write $80 = disable BART's slot-$E path
#define BART_REG_BURST0 0x80u // slot 1 burst enable; slot n at $80 - 8*(n-1)
#define BART_REG_LIMIT  0x88u // first offset the register file does not answer

// The ID value first-revision silicon returns.  Only prototype-era ROM code
// ever read it (the shipped image contains neither this constant nor the
// address), and it gates an interrupt-line swap that must never trigger, so
// the model deliberately answers with something else.
#define BART_ID_PROTOTYPE 0x43184000u

// Slots whose /NMRQ the pseudo-VIA2 slot bank carries: the board's
// first_nubus_slot through PDM_LAST_NUBUS_SLOT (pdm.h).  Bit = slot - 9, so
// $B..$E are bits 2..5; the three connectors ($C/$D/$E) are bits 3/4/5 —
// the set a booted OS actually enables — and bit 6 is the built-in video
// VBL.  Nothing enables or services bit 2, which is why $B is decoded but
// never a connector (pm8100.c).

// ============================================================
// Fault windows
// ============================================================
// Address ranges BART decodes but that no card answers: level-0 claims, the
// level beneath the slots' claims (nubus_decode_claim), so a card's regions
// answer the pages they occupy and what is left faults.

// One access, one fault — the width does not matter: the bridge times the
// whole transaction out and reports it once.  The data the CPU never
// receives is modelled as the floating bus ($FF), as everywhere else.
static void bart_fault(void *ctx, uint32_t offset, bool write) {
    pdm_bart_window_t *w = (pdm_bart_window_t *)ctx;
    LOG(4, "%s: unclaimed %s $%08X", w->what, write ? "write" : "read", w->base + offset);
    memory_signal_bus_error(w->base + offset, write);
}

static uint8_t bart_fault_read8(void *ctx, uint32_t offset) {
    bart_fault(ctx, offset, false);
    return 0xFF;
}

static uint16_t bart_fault_read16(void *ctx, uint32_t offset) {
    bart_fault(ctx, offset, false);
    return 0xFFFF;
}

static uint32_t bart_fault_read32(void *ctx, uint32_t offset) {
    bart_fault(ctx, offset, false);
    return 0xFFFFFFFFu;
}

static void bart_fault_write8(void *ctx, uint32_t offset, uint8_t value) {
    (void)value;
    bart_fault(ctx, offset, true);
}

static void bart_fault_write16(void *ctx, uint32_t offset, uint16_t value) {
    (void)value;
    bart_fault(ctx, offset, true);
}

static void bart_fault_write32(void *ctx, uint32_t offset, uint32_t value) {
    (void)value;
    bart_fault(ctx, offset, true);
}

// An inspection sees the floating bus a faulting read returns, without the fault.
static uint8_t bart_fault_peek8(void *ctx, uint32_t offset) {
    (void)ctx, (void)offset;
    return 0xFF;
}
static uint16_t bart_fault_peek16(void *ctx, uint32_t offset) {
    (void)ctx, (void)offset;
    return 0xFFFF;
}
static uint32_t bart_fault_peek32(void *ctx, uint32_t offset) {
    (void)ctx, (void)offset;
    return 0xFFFFFFFFu;
}

static const memory_interface_t bart_fault_iface = {
    .read_uint8 = bart_fault_read8,
    .read_uint16 = bart_fault_read16,
    .read_uint32 = bart_fault_read32,
    .write_uint8 = bart_fault_write8,
    .write_uint16 = bart_fault_write16,
    .write_uint32 = bart_fault_write32,
    .peek_uint8 = bart_fault_peek8,
    .peek_uint16 = bart_fault_peek16,
    .peek_uint32 = bart_fault_peek32,
};

// A window's page: the fault handlers, at the window's offset
static void bart_window_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    pdm_bart_window_t *w = owner;
    (void)page;
    *rd = *wr =
        (decode_side_t){.kind = DECODE_DEVICE, .dev = &bart_fault_iface, .dev_context = w, .base_addr = w->base};
}

// Claim one address window `w` with nothing behind it: every access that
// reaches it (no card's region answers the page) faults.
static void bart_claim_window(pdm_bart_window_t *w, memory_map_t *map, uint32_t base, uint32_t size, const char *what) {
    w->base = base;
    snprintf(w->what, sizeof(w->what), "%s", what);
    memory_claim(
        map, &(decode_claim_t){
                 .owner = w, .base = base, .size = size, .level = 0, .resolve = bart_window_resolve, .name = w->what});
}

// One of BART's empty windows.
static void bart_claim_empty(pdm_bart_t *b, memory_map_t *map, uint32_t base, uint32_t size, const char *what) {
    if (b->window_count >= PDM_BART_WINDOWS) {
        LOG(0, "bart: window table full; $%08X+$%X (%s) left undecoded", base, size, what);
        return;
    }
    bart_claim_window(&b->window[b->window_count++], map, base, size, what);
}

// No BART on this board (a 6100 without the NuBus adapter): the presence
// probe must fault.  `tst.b $F0000000` bus-errors, the ROM clears BARTExists,
// and the machine boots with zero NuBus slots.  The slot windows stay
// undecoded — with no bridge, nothing on the board claims them at all.
void pdm_bart_claim_absent(pdm_bart_window_t *w, memory_map_t *map) {
    bart_claim_window(w, map, PDM_BART_BASE, MEM_PAGE_SIZE, "BART absent");
}

// ============================================================
// Register file ($F0000000)
// ============================================================

// The per-slot burst-enable byte lives at $80 - 8*(slot-1) for slots 1..14
// (the shipping ROM's _HWPriv selector 12 computes exactly that, and its
// bset/bclr #8 on a byte toggles bit 0).  Map an offset back to its slot,
// or 0 when the offset is not one of the fourteen.
static int burst_slot_for_offset(uint32_t offset) {
    if (offset > BART_REG_BURST0 || offset < BART_REG_BURST0 - 8u * 13u)
        return 0;
    if ((BART_REG_BURST0 - offset) % 8u != 0)
        return 0;
    return 1 + (int)((BART_REG_BURST0 - offset) / 8u);
}

// A register read; above the register file the guest's read faults and an
// inspection (`peek`) sees the floating bus.
static uint8_t bart_reg_access(void *ctx, uint32_t offset, bool peek) {
    pdm_bart_t *b = ctx;
    if (offset >= BART_REG_LIMIT) {
        // Beyond the register file the chip answers nothing (decode
        // granularity above $87 is unknown; keep the window minimal and
        // fault outside it).
        if (!peek) {
            LOG(4, "bart: read above the register file: $%08X", PDM_BART_BASE + offset);
            memory_signal_bus_error(PDM_BART_BASE + offset, false);
        }
        return 0xFF;
    }
    int slot = burst_slot_for_offset(offset);
    if (slot)
        return b->burst[slot - 1];
    switch (offset) {
    case BART_REG_RESET:
        // What the presence probe reads.  The value is immaterial — that
        // the read COMPLETES is the whole signal (`TestForBart`).
        return 0x00;
    case BART_REG_SLOW:
        return b->slow;
    case BART_REG_SLOT_E:
        return b->slot_e_off;
    case BART_REG_ID:
    case BART_REG_ID + 1u:
    case BART_REG_ID + 2u:
    case BART_REG_ID + 3u:
        // Anything but the first-rev value: the only reader is the
        // prototype-era interrupt-swap hack, which must never fire.  (Its
        // constants are absent from the shipping ROM entirely.)  This used to
        // live in bart_reg_read32 alone, so a byte or word read of the ID
        // returned 0 while a long read returned $BCE7BFFF -- an access-width
        // inconsistency inside one register, and the byte path is the one a
        // memory.peek uses.  Answering per lane lets the wide paths compose,
        // the way hammerhead.c does for its 32-bit register file.
        return (uint8_t)((~BART_ID_PROTOTYPE) >> ((3u - (offset - BART_REG_ID)) * 8u));
    default:
        return 0x00;
    }
}

static uint8_t bart_reg_read8(void *ctx, uint32_t offset) {
    return bart_reg_access(ctx, offset, false);
}
static uint8_t bart_reg_peek8(void *ctx, uint32_t offset) {
    return bart_reg_access(ctx, offset, true);
}

static uint32_t bart_reg_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)bart_reg_read8(ctx, offset) << 24) | ((uint32_t)bart_reg_read8(ctx, offset + 1) << 16) |
           ((uint32_t)bart_reg_read8(ctx, offset + 2) << 8) | bart_reg_read8(ctx, offset + 3);
}

static uint16_t bart_reg_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((bart_reg_read8(ctx, offset) << 8) | bart_reg_read8(ctx, offset + 1));
}

static void bart_reg_write8(void *ctx, uint32_t offset, uint8_t value) {
    pdm_bart_t *b = ctx;
    if (offset >= BART_REG_LIMIT) {
        LOG(4, "bart: write above the register file: $%08X = $%02X", PDM_BART_BASE + offset, value);
        memory_signal_bus_error(PDM_BART_BASE + offset, true);
        return;
    }
    int slot = burst_slot_for_offset(offset);
    if (slot) {
        // Block-transfer enable for one slot.  Bursts and single beats are
        // indistinguishable to software here, so the bit is a latch the
        // Slot Manager can read back.
        b->burst[slot - 1] = value;
        LOG(2, "bart: slot $%X burst transfers %s", slot, (value & 1u) ? "enabled" : "disabled");
        return;
    }
    switch (offset) {
    case BART_REG_RESET:
        if (value & 0x80u) {
            // NuBus /RESET pulse.  The ROM issues it on every start
            // (including a soft restart, where the line is never asserted
            // by hardware), so fan it out to the seated cards exactly as
            // the pin does.
            b->reset_pulses++;
            LOG(2, "bart: NuBus /RESET pulse (%u)", b->reset_pulses);
            nubus_reset_cards(b->machine);
        }
        break;
    case BART_REG_SLOW:
        b->slow = value; // wait-state bit; nothing in the ROM writes it
        break;
    case BART_REG_SLOT_E:
        // "Disable slot $E" — decode plus BART's own interrupt output for
        // it.  Every 7100/8100 boot writes $80 here; a production 6100
        // skips the write (its GetCPUIDReg promotes $3010 to $3011, which
        // is what the ROM's guard tests).  Slot $E on these boards is the
        // PDS video pseudo-slot, whose window the PDS claims on the CPU
        // bus rather than through BART, so this is a pure latch for us.
        b->slot_e_off = value;
        LOG(2, "bart: slot $E path %s", (value & 0x80u) ? "disabled" : "enabled");
        break;
    default:
        break;
    }
}

static void bart_reg_write16(void *ctx, uint32_t offset, uint16_t value) {
    bart_reg_write8(ctx, offset, (uint8_t)(value >> 8));
    bart_reg_write8(ctx, offset + 1, (uint8_t)value);
}

static void bart_reg_write32(void *ctx, uint32_t offset, uint32_t value) {
    bart_reg_write16(ctx, offset, (uint16_t)(value >> 16));
    bart_reg_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// Wiring
// ============================================================

// Build the bridge's address decode: every window is claimed empty, beneath
// the slots' claims, so each card's own regions answer the pages they occupy.
static void bart_decode(pdm_bart_t *b, memory_map_t *map) {
    b->reg_interface.read_uint8 = bart_reg_read8;
    b->reg_interface.read_uint16 = bart_reg_read16;
    b->reg_interface.read_uint32 = bart_reg_read32;
    b->reg_interface.write_uint8 = bart_reg_write8;
    b->reg_interface.write_uint16 = bart_reg_write16;
    b->reg_interface.write_uint32 = bart_reg_write32;
    b->reg_interface.peek_uint8 = bart_reg_peek8; // wider peeks compose
    b->reg_interface.peek_uint16 = NULL;
    b->reg_interface.peek_uint32 = NULL;

    // The register file.  Page granularity is ours, not the chip's; inside
    // the page the file answers $00..$87 and faults above it.
    memory_map_add(map, PDM_BART_BASE, MEM_PAGE_SIZE, "BART registers", &b->reg_interface, b);

    // Standard slot space (16 MB per slot) and super slot space (256 MB per
    // slot) for every declared connector, named per slot so a fault log and
    // the memory map both say which one.
    // What the BRIDGE decodes, which is a property of the chip and the board
    // wiring — NOT of which connectors happen to be declared as sockets.
    // Deriving it from the slot table (as this once did) makes the memory
    // map move whenever the socket numbering is edited: renumbering the
    // connectors to $C/$D/$E silently dropped the $B window (so accesses
    // there read $FF instead of faulting) and added $E's super slot space
    // (so accesses there faulted instead of reading $FF).  Either change is
    // visible to the ROM's slot scan, and together they moved the 7.5
    // System heap by 78K — the 7100's About box lost exactly that much.
    //
    // Standard slot space (16 MB each) for $B..$E, super slot space
    // (256 MB each) for $B..$D.  $B is decoded but is not a connector
    // (pm8100.c); $E is the PDS video pseudo-slot, whose standard window
    // still has to answer because the Start Manager probes its declaration
    // ROM for a "VidReset" signature on EVERY boot, before the Slot Manager
    // runs, and whose super slot space the PDS claims on the CPU bus.
    // The Workgroup Server 9150's fourth connector adds slot $A to both
    // windows (wgs9150.c).
    for (uint32_t slot = b->first_slot; slot <= PDM_LAST_NUBUS_SLOT; slot++) {
        char name[24];
        snprintf(name, sizeof(name), "NuBus slot $%X", slot);
        bart_claim_empty(b, map, nubus_slot_base(slot), 0x01000000u, name);
        if (slot == PDM_LAST_NUBUS_SLOT)
            continue;
        snprintf(name, sizeof(name), "NuBus super slot $%X", slot);
        bart_claim_empty(b, map, nubus_super_slot_base(slot), 0x10000000u, name);
    }
}

// Drive one slot's /NMRQ.  The line does not pass through BART at all: it
// runs from the connector to an AMIC pin, and the Slot Manager reads it
// from the pseudo-VIA2 slot bank.  The receiver of the bridge's slots' lines
// (card_slots_connect_irq), so it lives with the bridge and forwards to AMIC.
void pdm_bart_slot_irq(void *bart, int slot, bool active) {
    pdm_bart_t *b = bart;
    // The 9150's FAT AMIC adds slot $A's line at bit 1 (wgs9150.c).
    if (slot < b->first_slot || slot > PDM_LAST_NUBUS_SLOT) {
        LOG(1, "bart: slot $%X has no interrupt line on this board", slot);
        return;
    }
    LOG(3, "bart: slot $%X /NMRQ %s", slot, active ? "asserted" : "released");
    pdm_amic_set_slot_irq(b->amic, slot, active);
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// BART's block: its register latches.
static void bart_life_save(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, self, PDM_BART_SAVED, "bart");
}
static void bart_life_load(void *self, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, self, PDM_BART_SAVED, "bart");
}
static const object_life_t bart_life = {.save = bart_life_save, .load = bart_life_load};

// The /RESET values of its latches (the board's /RESET net reaches them);
// the NuBus /RESET fan-out to the cards themselves is the bus controller's
// (system_reset_devices).
void pdm_bart_reset(pdm_bart_t *b) {
    memset(b, 0, PDM_BART_SAVED);
}

// BART's register file at power-on, its decode of its slots' space, and its
// empty windows beneath the cards.
static void *bart_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    pdm_bart_t *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->machine = cfg;
    b->first_slot = pdm_board(cfg)->first_nubus_slot;
    b->slots = nubus_decode_claim(cfg);
    bart_decode(b, cfg->memory_map);
    return b;
}
static void bart_destroy(void *state, config_t *cfg) {
    (void)cfg;
    pdm_bart_t *b = state;
    nubus_decode_free(b->slots);
    free(b);
}
static const object_build_ops_t bart_build = {.construct = bart_construct, .destroy = bart_destroy};
const class_desc_t pdm_bart_class = {
    .build = &bart_build,
    .life = &bart_life,
    .name = "bart",
    .doc = "BART, the NuBus bridge: decodes slot space",
};
