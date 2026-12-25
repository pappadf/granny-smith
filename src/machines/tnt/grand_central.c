// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// grand_central.c
// Grand Central (343S1125) — the I/O controller behind almost every
// non-video device: a 128 KB window at the base of Bandit 1's pass-through
// memory region ($F3000000) holding the interrupt controller, eleven DBDMA
// engines, and the apertures of every legacy I/O cell.
//
// The chip is LITTLE-ENDIAN behind a big-endian bus with no byte-lane
// swapper: 32-bit registers (the interrupt block, DBDMA, BoxID) are
// reached with lwbrx/stwbrx by the guest and swapped at this model's edge
// (TNT_LE32); byte-wide device cells need no swapping and sit on $10
// centres (VIA: $200) so each occupies its own aligned longword slot —
// they are byte-access only, and wider access logs and reads open bus.
//
// Populated here: the interrupt block (+$20..$2C), the DBDMA channel
// windows (+$8000+n*$100 — the engine itself is dbdma.c), the VIA1/Cuda
// window (+$16000), BoxID (+$1A000), the banked NVRAM (+$1D000 port /
// +$1F000 data window), AWACS (+$14000) and the RaDACal RAMDAC (+$1B000 —
// control.c).  An aperture with no model behind it logs and reads open bus.
//
// Register truth: the shipping ROM's Open Firmware device tree and 68k
// DecoderInfo tables, the ROM's own NanoKernel interrupt handler, and
// OSF/Apple MkLinux DR3 (powermac_pci.h, whose window offsets match entry
// for entry).  Interrupt semantics: see the interrupt-block comments.

#include "tnt.h"

#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h"
#include "dbdma.h"
#include "dma_mem.h"
#include "escc_dbdma.h"
#include "floppy.h"
#include "irq_controller.h"
#include "log.h"
#include "machine.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "nvram8k.h"
#include "object.h"
#include "object_order.h"
#include "of_nvram.h"
#include "pci.h"
#include "ppc.h"
#include "regfile.h"
#include "scc.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_mesh.h"
#include "sound_surface.h"
#include "via.h"

#include <stdio.h>
#include <string.h>

LOG_CLASS(grand_central, .role = "interrupt_router");

// Island offsets (relative to $F3000000)
#define OFF_INTS      0x00020u // +$20 Events / +$24 Mask / +$28 Clear / +$2C Levels
#define OFF_DBDMA     0x08000u // channels 0-10 at +$8000+n*$100 (dbdma.c)
#define OFF_DBDMA_END (OFF_DBDMA + 0x100u * DBDMA_CHANNELS_GRAND_CENTRAL)
#define OFF_SCSI0     0x10000u // 53C94, external bus
#define OFF_MACE      0x11000u // MACE Ethernet
#define OFF_SCCLEG    0x12000u // SCC legacy aperture
#define OFF_ESCC      0x13000u // ESCC: channel B at +0, channel A at +$20
#define OFF_AWACS     0x14000u // AWACS codec + sound control
#define OFF_SWIM3     0x15000u // SWIM3 floppy: 16 regs on $10 centres (swim3.c)
#define OFF_VIA       0x16000u // VIA1/Cuda: 16 byte regs on $200 centres (8 KB)
#define OFF_MESH      0x18000u // MESH, internal bus
#define OFF_EPROM     0x19000u // Ethernet address PROM (+ the ANS MP doorbell)
#define OFF_BOXID     0x1A000u // machine-identification register (LE)
#define OFF_RADACAL   0x1B000u // RAMDAC colormap bank
#define OFF_LCDGB     0x1C000u // GBUS device 3: ANS front-panel LCD (lcd.c)
#define OFF_BREG2     0x1E000u // ANS Board Register 2: environment (gbus.c)
#define OFF_NVPORT    0x1D000u // NVRAM bank-select port
#define OFF_NVDATA    0x1F000u // NVRAM data window: byte j at +j*$10

// Interrupt-register offsets within the block
#define INT_EVENTS 0x20u
#define INT_MASK   0x24u
#define INT_CLEAR  0x28u
#define INT_LEVELS 0x2Cu

// The NanoKernel's per-interrupt acknowledge: a write of $80000000 to
// InterruptClear is a MODE acknowledge, not a source clear — it must not
// clear pending device bits or the guest loses interrupts.
#define INT_MODE_ACK 0x80000000u

// ============================================================
// BoxID ($F301A000, little-endian bit numbering — the guest reads lwbrx)
// ============================================================
// Bit map, pinned empirically at ladder rungs T4/T6 (the community's
// "bits 11-12 model code" reading is dead — both identification halves
// decoded from the ROM):
//   0-5   PCI slot power/present pins (empty slots: 0)
//   6-7   SCC RTS-A/B readback
//   8     factory-test strap; POST tests it (modeled pulled high = normal;
//         set sends the boot into the ROM's serial test monitor)
//   9     microphone sense
//   10    Ethernet 10BT link
//   11    SET = 8500 (the 68k identification routine at ROM $FFC14844)
//   12    unread by either identification
//   13    SET = 7500 (Open Firmware's model decode splits the 7500/8500
//         class — selected by Hammerhead +$20 bit 31 — on this bit)
//   14    MESH / fast-SCSI present (all three TNT boards)
//   15    unused, pulled high
// The per-model composite values live in the board descriptors (pm7500.c
// etc.); bits 0-5 are added here from the live slot population, because
// they are not a board constant — they are the power/present pins of the
// machine's PCI sockets, and an empty socket reads 0.

// The BoxID as software sees it: the board's straps plus one presence bit
// per POPULATED socket (bit n-1 for slot n, in the machine's declared slot
// order).  The builtin VCI entry is not a socket and contributes nothing.
uint32_t tnt_gc_boxid(tnt_gc_t *gc) {
    uint32_t id = gc->desc->boxid;
    for (const pci_slot_decl_t *d = gc->machine->machine->pci_slots; d && d->slot; d++) {
        if (d->kind != PCI_SLOT_SOCKET || d->slot < 1 || d->slot > 6)
            continue;
        if (pci_slot_device(gc->machine, d->slot))
            id |= 1u << (d->slot - 1);
    }
    // On a Network Server this same register is Board Register 1, and its
    // top byte is live board state rather than straps: the two active-low
    // keyswitch lines and TwoSuppliesH (gbus.c).  Bits 14 and 15 are NOT
    // the Macintosh boards' "MESH present" / idle-high pair there.
    if (gc->desc->has_gbus)
        id |= tnt_gbus_boxid_bits(gc->gbus);
    return id;
}

// ============================================================
// Interrupt fabric
// ============================================================

// The sources driving the CPU line in the selected clear mode (see
// tnt_gc_recompute); the object node's `active` reports the same set.
static uint32_t gc_active_bits(const tnt_gc_t *gc) {
    return gc->int_mode1 ? (gc->int_latch & gc->int_mask) : (gc->int_events & gc->int_mask);
}

void tnt_gc_recompute(tnt_gc_t *gc) {
    // Clear-mode 1 (the NanoKernel's scheme, selected by the $80000000
    // acknowledge): the CPU line is an OUTPUT LATCH, held PER SOURCE — a
    // source's bit is set by any CHANGE of it while enabled (assertion or
    // deassertion; see tnt_gc_set_source) or by an enabled event edge,
    // cleared by the acknowledge, re-asserted only by the NEXT change.
    // The handler classifies from Levels & Mask; a level a guest leaves
    // unserviced does not re-fire until its next change, and the kernel's
    // rfi does not land straight back in the handler.
    //
    // The mask gates the OUTPUT and not just the latching, because a guest
    // that masks a source has to be able to quiet it: AIX polls the
    // fast/wide SCSI controllers and leaves their externals masked, and a
    // latch the mask could not reach held the line up for a source the
    // guest had deliberately turned off.
    // Mode 0 (power-on; the MkLinux and Rhapsody scheme): the line follows
    // the edge-latched Events, gated by the mask, and drops when the guest
    // clears them by explicit W1C -- even while a source's level is still
    // up.  Live levels are not a term: on this controller family, unmasking
    // a source whose level is already up neither sets its event nor
    // requests an interrupt (the guests' drivers re-trigger such a source
    // in software for exactly that reason).  Rhapsody DR2's dispatcher reads Events, writes them back to Clear
    // and only queues each source to its driver thread (the 53C94 handler
    // neither masks the source nor touches the chip); a line that also
    // followed live levels livelocked it on the 53C94's still-asserted
    // select-timeout interrupt before the driver thread could ever run.
    ppc_set_ext_irq(gc->cpu, gc_active_bits(gc) != 0);
}

// The consistency pass's invariant (consistency.h): the CPU's latched
// external-interrupt level is the one the saved interrupt block drives.
static bool tnt_gc_irq_consistent(void *ctx, char *why, size_t n) {
    const tnt_gc_t *gc = ctx;
    bool want = gc_active_bits(gc) != 0;
    if (ppc_ext_irq(gc->cpu) == want)
        return true;
    snprintf(why, n, "Grand Central drives %d, the CPU's input is %d", want, !want);
    return false;
}

// An enabled source edge sets the mode-1 output latch.
static void gc_edge(tnt_gc_t *gc, uint32_t bit) {
    gc->int_events |= bit;
    if (gc->int_mask & bit)
        gc->int_latch |= bit;
}

void tnt_gc_set_source(tnt_gc_t *gc, int n, bool level) {
    uint32_t bit = 1u << n;
    bool was = (gc->int_levels & bit) != 0;
    if (level) {
        gc->int_levels |= bit;
        // Events latch source EDGES; a still-asserted source re-latches
        // only on its next assertion edge.
        if (!was)
            gc_edge(gc, bit);
    } else {
        gc->int_levels &= ~bit;
        // DEASSERTION of an enabled source latches too: mode 1 is an
        // interrupt-on-CHANGE scheme (same law as AMIC INTMODE=1, amic.c).
        // The deassert interrupt is how the NanoKernel learns a source went
        // away — ExtIntHandlerTNT re-reads Levels, finds them quiet, and
        // stores 68k IPL 0 through EmuIntLevelPtr.  Nothing else in the
        // kernel/emulator contract lowers the posted IPL (the emulator's
        // delivery path never touches it, and the TNT handler stores the
        // IplValue without the $8000 reprioritize flag), so without this
        // the 68k emulator redelivers the stale level forever and the
        // boot's base context never runs again after its first unmask.
        if (was && (gc->int_mask & bit))
            gc->int_latch |= bit;
    }
    if (was != level)
        LOG(3, "source %d %s (events=$%08X levels=$%08X mask=$%08X latch=$%08X)", n, level ? "asserted" : "cleared",
            gc->int_events, gc->int_levels, gc->int_mask, gc->int_latch);
    tnt_gc_recompute(gc);
}

void tnt_gc_pulse_event(tnt_gc_t *gc, int n) {
    gc_edge(gc, 1u << n);
    tnt_gc_recompute(gc);
}

// The interrupt block is 32-bit little-endian; `value` here is the
// little-endian register value (the dispatcher swaps at the bus edge).
static uint32_t int_read(tnt_gc_t *gc, uint32_t offset) {
    LOG(5, "int read +$%02X (events=$%08X levels=$%08X mask=$%08X latch=$%08X)", offset, gc->int_events, gc->int_levels,
        gc->int_mask, gc->int_latch);
    switch (offset) {
    case INT_EVENTS:
        return gc->int_events;
    case INT_MASK:
        return gc->int_mask;
    case INT_CLEAR:
        return 0; // write-only
    case INT_LEVELS:
        return gc->int_levels; // live, never latched
    default:
        LOG(1, "interrupt-block read of unwired +$%02X", offset);
        return 0;
    }
}

static void int_write(tnt_gc_t *gc, uint32_t offset, uint32_t value) {
    switch (offset) {
    case INT_EVENTS:
    case INT_CLEAR:
        // W1C into Events — except the mode-acknowledge bit, which clears
        // no device bits (see INT_MODE_ACK above).  A Clear write also
        // selects the clear mode from bit 31: the NanoKernel writes
        // $80000000 on every interrupt (mode 1), MkLinux writes the event
        // bits themselves (mode 0).
        gc->int_events &= ~(value & ~INT_MODE_ACK);
        if (offset == INT_CLEAR) {
            gc->int_mode1 = (value & INT_MODE_ACK) != 0;
            if (gc->int_mode1)
                gc->int_latch = 0; // the acknowledge drops the line
        }
        LOG(4, "clear $%08X -> events $%08X (mode %d)", value, gc->int_events, gc->int_mode1);
        // The DBDMA channels (sources 0-10) hold their completion request
        // as a level until acknowledged here (tnt_dbdma_irq): the clear
        // deasserts it, which in mode 1 is itself the change the
        // NanoKernel needs to lower the posted IPL again.
        for (int n = 0; n < DBDMA_CHANNELS_GRAND_CENTRAL; n++) {
            uint32_t bit = 1u << n;
            if ((value & bit) && (gc->int_levels & bit))
                tnt_gc_set_source(gc, n, false);
        }
        break;
    case INT_MASK: {
        // Enabling a source whose event or level is already pending
        // counts as an edge for the mode-1 latch (the enable is the first
        // moment the controller may assert for it).
        uint32_t newly = value & ~gc->int_mask;
        gc->int_mask = value;
        gc->int_latch |= (gc->int_events | gc->int_levels) & newly;
        LOG(4, "mask = $%08X (pc=%08X)", value, ppc_get_pc(gc->cpu));
        break;
    }
    case INT_LEVELS:
        LOG(1, "write to read-only Levels ($%08X) ignored", value);
        break;
    default:
        LOG(1, "interrupt-block write of unwired +$%02X = $%08X", offset, value);
        break;
    }
    tnt_gc_recompute(gc);
}

// ============================================================
// NVRAM (banked two-aperture model)
// ============================================================
// Port at +$1D000 selects a 32-byte bank (bank = byte offset / 32); the
// data window at +$1F000 exposes the bank's 32 bytes on $10 centres.
// 8 KB total = 256 banks.  POST logs into it before anything else works,
// so it is live from reset; the contents survive machine reset (it is
// non-volatile) and are checkpointed with the family blob.

// The data window decodes FIVE address bits for the cell — (offset >> 4) &
// $1F — and ignores the rest, so the window WRAPS every $200 bytes rather
// than ending.  POST leans on that: its NVRAM pattern test writes 4-byte
// values at cells $1D..$1F with its plain "+$10 per byte" accessor, so the
// last byte lands at +$200 and must alias cell 0 of the same bank (as the
// part wires it) for the read-back to match.  A model that dropped it
// failed every warm boot's "MainLBU NVRAM" test.
static uint32_t nvram_cell(uint32_t offset) {
    return (offset >> 4) & 0x1Fu;
}

static uint8_t nvram_read(tnt_gc_t *gc, uint32_t offset) {
    if ((offset & 0xFu) != 0) {
        LOG(1, "NVRAM data read off-centre +$%03X", offset);
        return 0xFF;
    }
    uint32_t idx = ((uint32_t)gc->nvram_bank * 32u + nvram_cell(offset)) % TNT_NVRAM_SIZE;
    if (idx >= 0x1300u && idx < 0x1400u)
        LOG(5, "XPRAM read nv[$%04X] -> $%02X", idx, gc->nvram[idx]);
    return gc->nvram[idx];
}

static void nvram_write(tnt_gc_t *gc, uint32_t offset, uint8_t value) {
    if ((offset & 0xFu) != 0) {
        LOG(1, "NVRAM data write off-centre +$%03X = $%02X", offset, value);
        return;
    }
    uint32_t idx = ((uint32_t)gc->nvram_bank * 32u + nvram_cell(offset)) % TNT_NVRAM_SIZE;
    if (idx >= 0x1300u && idx < 0x1400u)
        LOG(5, "XPRAM write nv[$%04X] = $%02X (pc=%08X)", idx, value, ppc_get_pc(gc->cpu));
    else
        LOG(4, "NVRAM write nv[$%04X] = $%02X (pc=%08X)", idx, value, ppc_get_pc(gc->cpu));
    gc->nvram[idx] = value;
}

// ============================================================
// Island dispatch
// ============================================================

// === Object node: machine.gc ================================================
//
// Grand Central is the whole interrupt controller of a 7500/8500/9500 and an
// ANS, and it is the chip whose two clear modes make an IRQ storm here
// specifically hard to read: in mode 0 the line follows
// (events & mask), in mode 1 it follows (latch & mask) alone, and
// which mode you are in is invisible from the register values.  So the four
// raw registers and the mode are all first-class here, and `active`
// overrides the generic `pending & enabled` to answer for the mode actually
// selected.

static tnt_gc_t *gc_obj(void *ctx) {
    return ctx;
}

static uint32_t gc_obj_pending(void *ctx) {
    const tnt_gc_t *gc = gc_obj(ctx);
    return gc->int_events | gc->int_levels;
}
static uint32_t gc_obj_enabled(void *ctx) {
    return gc_obj(ctx)->int_mask;
}
static uint32_t gc_obj_active(void *ctx) {
    const tnt_gc_t *gc = gc_obj(ctx);
    return gc_active_bits(gc); // the sources driving the line, as recompute drives it
}
// A PowerPC has one external-interrupt pin, not an IPL: 1 = asserted.
static int gc_obj_ipl(void *ctx) {
    return gc_obj_active(ctx) ? 1 : 0;
}

static const irq_controller_ops_t gc_irq_ops = {
    .chip = "Grand Central",
    .pending = gc_obj_pending,
    .enabled = gc_obj_enabled,
    .active = gc_obj_active,
    .ipl = gc_obj_ipl,
};

#define GC_U32_ATTR(NAME, EXPR)                                                                                        \
    static value_t gc_attr_##NAME(struct object *self, const member_t *m) {                                            \
        (void)m;                                                                                                       \
        const tnt_gc_t *gc = gc_obj(object_data(self));                                                                \
        value_t v = val_uint(4, (EXPR));                                                                               \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

GC_U32_ATTR(events, gc->int_events)
GC_U32_ATTR(levels, gc->int_levels)
GC_U32_ATTR(mask, gc->int_mask)
GC_U32_ATTR(latch, gc->int_latch)

static DEF_GETTER(gc_attr_clear_mode) {
    return val_uint(1, gc_obj(object_data(self))->int_mode1 ? 1u : 0u);
}

static const member_t gc_members[] = {
    {.kind = MK_ATTR,
     .name = "control_depth",
     .doc = "The depth Control's driver saved in the NVRAM, in bpp (8/16/32; 0 = not saved yet), read at boot",
     .attr = {.type = VK_UINT, .get = tnt_gc_attr_control_depth, .set = tnt_gc_attr_control_depth_set}              },
    IRQ_CONTROLLER_MEMBERS(&gc_irq_ops){.kind = MK_ATTR,
     .name = "events",
     .doc = "Edge-latched source rising edges (write-1-to-clear in mode 0)",
     .attr = {.type = VK_UINT,
                                                 .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE,
                                                 .get = gc_attr_events,
                                                 .set = NULL}                                                       },
    {.kind = MK_ATTR,
     .name = "source_levels",
     .doc = "Live source picture, never latched",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = gc_attr_levels, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mask",
     .doc = "Per-source enables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = gc_attr_mask, .set = NULL}                   },
    {.kind = MK_ATTR,
     .name = "latch",
     .doc = "Mode-1 per-source output latch",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = gc_attr_latch, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "clear_mode",
     .doc = "0 = power-on (events & mask); 1 = NanoKernel acknowledge (latch & mask)",
     .attr = {.type = VK_UINT, .get = gc_attr_clear_mode, .set = NULL}                                              },
};

// Grand Central's interrupt block and NVRAM bank port, with its PCI header;
// its store is the nvram node's.
#define TNT_GC_REG_BYTES offsetof(tnt_gc_t, nvram)
static void gc_life_save(void *obj, checkpoint_t *cp) {
    tnt_gc_t *gc = obj;
    system_write_checkpoint_data(cp, gc, TNT_GC_REG_BYTES);
    CP_FIELD(system_write_checkpoint_data, cp, gc->dev.cfg); // its PCI header
}
static void gc_life_load(void *obj, checkpoint_t *cp) {
    tnt_gc_t *gc = obj;
    system_read_checkpoint_data(cp, gc, TNT_GC_REG_BYTES);
    CP_FIELD(system_read_checkpoint_data, cp, gc->dev.cfg);
}
static const object_life_t gc_life = {.save = gc_life_save, .load = gc_life_load};

// (gc_build: its children, construct and connect are with the island below)
static const object_build_ops_t gc_build;

const class_desc_t tnt_gc_class = {
    .build = &gc_build,
    .life = &gc_life,
    .name = "grand_central",
    .role = "interrupt_router",
    .doc = "Grand Central, the PCI Power Mac I/O controller: interrupt state",
    .members = gc_members,
    .n_members = sizeof(gc_members) / sizeof(gc_members[0]),
};

// control_depth: the built-in Control video's saved depth, in bits per
// pixel, in the store behind Grand Central (its nvram).  The
// driver keeps one Name Registry record, 'gprf', whose data is {0, display
// mode, depth index 0/1/2 = 8/16/32 bpp, monitor code, 0...}; it reads it
// at boot and rewrites it when the depth changes.  0 = no record yet.
static uint8_t *gprf_data(uint8_t *nv) {
    return of_nvram_nr_find(nv, "gprf");
}

// Control's saved depth in the store (machine.board.pci_bridge[0].gc.control_depth).
DEF_GETTER(tnt_gc_attr_control_depth) {
    tnt_gc_t *gc = object_data(self);
    uint8_t *d = gc && gc->nvram ? gprf_data(gc->nvram) : NULL;
    return val_uint(1, (d && d[2] <= 2) ? (8u << d[2]) : 0);
}

// The record a first save writes for each monitor sense (Control's own
// mode number and monitor code, measured per strap).
static void gprf_mode_for_sense(uint8_t sense, uint8_t *mode, uint8_t *code) {
    switch (sense) {
    case 0x0:
        *mode = 0x12;
        *code = 0x08;
        break; // 21" two-page, 1152x870
    case 0x1:
        *mode = 0x07;
        *code = 0x05;
        break; // portrait, 640x870
    case 0x2:
        *mode = 0x02;
        *code = 0x02;
        break; // 12", 512x384
    case 0x7:
        *mode = 0x06;
        *code = 0x00;
        break; // no monitor
    default:
        *mode = 0x06;
        *code = 0x03;
        break; // 13"/14" hi-res, 640x480
    }
}

DEF_SETTER(tnt_gc_attr_control_depth_set) {
    tnt_gc_t *gc = object_data(self);
    tnt_control_t *c = gc->control;
    bool ok = true;
    uint64_t bpp = val_as_u64(&in, &ok);
    value_free(&in);
    if (gc->desc->kind != TNT_BOARD_MAC)
        return val_err("control_depth: this board has no built-in Control video");
    uint8_t idx = bpp == 8 ? 0 : bpp == 16 ? 1 : bpp == 32 ? 2 : 0xFF;
    if (!ok || idx == 0xFF)
        return val_err("control_depth: 8, 16 or 32");
    uint8_t *d = gprf_data(gc->nvram);
    if (d) {
        d[2] = idx;
        return val_none();
    }
    // No record yet: write the one the driver's first save would, for the
    // monitor on the port.  Location: PCI bus 0 through one bridge, Chaos
    // device $0B -- the Control node's path.
    static const uint8_t control_location[6] = {0x11, 0x40, 0x00, 0x00, 0x10, 0x0B};
    uint8_t mode = 0, code = 0;
    gprf_mode_for_sense((uint8_t)(~c->mon_grounded & 7u), &mode, &code);
    const uint8_t data[OF_NVRAM_NR_DATA] = {0, mode, idx, code, 0, 0, 0, 0};
    if (!of_nvram_nr_add(gc->nvram, control_location, "gprf", data))
        return val_err("control_depth: the Name Registry area is full");
    return val_none();
}

void tnt_gc_reset(tnt_gc_t *gc) {
    // Power-on: everything masked, nothing latched.  NVRAM contents are
    // deliberately NOT touched — the store is non-volatile (tnt.c zeroes
    // it once at machine construction).
    gc->int_events = 0;
    gc->int_mask = 0;
    gc->int_levels = 0;
    // The mode-1 output latch and the clear-mode selector, which this said
    // "nothing latched" about while leaving both standing.  With int_mask zero
    // the line is quiet either way, so nothing fired immediately -- but the
    // moment post-reset firmware writes its first mask, stale pre-reset latch
    // bits inside it assert the CPU line for sources that never re-asserted.
    // And a clear mode surviving a reset means a machine restarted out of
    // MkLinux boots the ROM in mode 1 instead of the power-on mode 0.
    gc->int_latch = 0;
    gc->int_mode1 = false;
    gc->nvram_bank = 0;
}

// ============================================================
// Grand Central's PCI presence — device 16 on Bandit 1
// ============================================================
// Apple's own device tree calls it /gc@10, and Open Firmware does issue a
// command + BAR write at IDSEL 16 during probe-slots.  What that write
// lands on was an open question until the diagnostic utility's bridge
// test named the vendor; the header below is the generic type-0 one with
// Grand Central's ids.
//
// Note also what Grand Central is NOT: its 128 KB island at $F3000000 is
// reached by PASS-THROUGH MEMORY cycles, not through a BAR (ANS developer
// note §4.2.1), so tnt.c maps it at a fixed address and no BAR is
// declared here.
static const char *gc_pci_name(const pci_device_t *dev) {
    (void)dev;
    return "Grand Central";
}

// The identity, recovered from the Network Server Diagnostic Utility's
// PCI bridge test (`CheckPCI`): it reads config dword 0 of IDSEL 16 on
// Bandit 1 and reports "Grand Central not found" unless the vendor is
// Apple ($106B); the device id is Apple's Grand Central number ($0002 --
// Bandit is $0001, O'Hare $0007), the class the "unassigned" $FF0000 the
// part reports.  No BARs (see above); the command register latches.
static const pci_config_decl_t gc_decl = {
    .vendor_id = 0x106Bu,
    .device_id = 0x0002u,
    .revision = 0x02u,
    .class_code = 0xFF0000u,
    .header_type = 0x00u,
    .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER,
};

static const pci_device_ops_t gc_pci_ops = {
    .name = gc_pci_name,
};

void tnt_gc_pci_attach(tnt_gc_t *gc, pci_bus_t *bus) {
    gc->dev.ops = &gc_pci_ops;
    gc->dev.decl = &gc_decl;
    gc->dev.priv = gc;
    pci_cfg_reset(&gc->dev);
    pci_bus_add_device(bus, &gc->dev, 16); // its header: the gc node's block
}

// --- The ESCC aperture and its four DBDMA channels --------------------------
//
// The aperture decode and the DBDMA ports are shared with Heathrow
// (runtime/escc_dbdma.c).  Grand Central gives each SCC channel a transmit
// and a receive DBDMA channel: 4/5 for A, 6/7 for B.

#define SCC_DMA_TX_A 4 // channel A transmit (B transmit is 6)
#define SCC_DMA_RX_A 5 // channel A receive (B receive is 7)

void tnt_gc_take_core(tnt_gc_t *gc, const ppc_core_t *core, const char *model) {
    gc->core = *core;
    escc_dbdma_init(&gc->escc_dma, core->scc, gc->dbdma, SCC_DMA_TX_A, SCC_DMA_RX_A);
    board_io_bind_port(&gc->io, BOARD_DEV_VIA1, core->via1, &via_reg_port);
    board_io_bind_port(&gc->io, BOARD_DEV_SCC, core->scc, &scc_reg_port);
    board_io_validate(&gc->io, model);
}

// The interrupt lines into Grand Central: VIA1's aggregate IRQ -> 18 (level;
// the NanoKernel classifies it to 68k IPL 1); the ESCC cell's per-channel
// lines -> 15 (ch A) and 16 (ch B), separate sources (and separate
// device-tree interrupts), as on Heathrow.  The ROM's handler reads RR3 and
// services both channels whichever source called it, so it does not
// depend on which line is up; a per-channel guest handler does.
void tnt_gc_via1_irq(void *gc, bool active) {
    tnt_gc_set_source(gc, TNT_INT_VIA1, active);
}
void tnt_gc_scc_irq(void *ctx, bool active) {
    tnt_gc_t *gc = ctx;
    unsigned chans = active ? scc_irq_channels(gc->core.scc) : 0;
    tnt_gc_set_source(gc, TNT_INT_SCCA, (chans & 1) != 0);
    tnt_gc_set_source(gc, TNT_INT_SCCB, (chans & 2) != 0);
}

// --- Island byte decode ------------------------------------------------------
//
// One row per register block, read / peek / write side by side, walked by the
// shared I/O engine (board_io.h).  The board deltas (the Network Servers'
// GBUS blocks, the Macintosh boards' MESH) are row guards, so each
// block and its guard are written once for both directions.

// The Network Server boards (Shiner) carry the GBUS island.
static bool gc_has_gbus(config_t *cfg) {
    return tnt_board(cfg)->has_gbus;
}

// MESH is absent on the Network Servers (board delta #4): the aperture
// decodes nothing there.
static bool gc_has_mesh(config_t *cfg) {
    return tnt_board(cfg)->has_mesh;
}

// A byte store to a block that only answers reads (or only longwords):
// nothing latches it.
static void gc_open_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)owner, (void)win_off;
    LOG(1, "byte write of unwired island offset +$%05X = $%02X", addr, value);
}

// Byte j of a DBDMA channel's little-endian register: the SCSI Manager reads
// channel 0's device status bits (s0-s7) this way.
static uint8_t gc_dbdma_read8(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    uint32_t reg = dbdma_reg_read(gc->dbdma, (int)(win_off >> 8), win_off & 0xFCu);
    return le_lane8(reg, win_off);
}

// 53C94: sixteen byte-wide registers on $10 centres (the row's STRIDE_16
// hands over the register number).
static uint8_t gc_scsi_read(void *owner, uint32_t reg, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return scsi_53c96_read(gc->scsi96, reg);
}
static uint8_t gc_scsi_peek(void *owner, uint32_t reg, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return scsi_53c96_peek(gc->scsi96, reg);
}
static void gc_scsi_write(void *owner, uint32_t reg, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    (void)addr;
    scsi_53c96_write(gc->scsi96, reg, value);
    // A command that raised DREQ (a DMA select's CDB, a DMA data phase)
    // restarts DBDMA channel 0, which may have stalled waiting for it
    if (gc->dbdma && scsi_53c96_dreq(gc->scsi96) && dbdma_active(gc->dbdma, 0))
        dbdma_kick(gc->dbdma, 0);
}

// MACE: thirty-two byte-wide registers on $10 centres (tnt_mace.c).
BOARD_IO_AT_READ(gc_mace_read, tnt_gc_t, tnt_mace_read)
BOARD_IO_AT_READ(gc_mace_peek, tnt_gc_t, tnt_mace_peek)
BOARD_IO_AT_WRITE(gc_mace_write, tnt_gc_t, tnt_mace_write)

// The ESCC aperture: only the four channel registers (+$00..+$3F) reach the
// cell (runtime/escc_dbdma.c).
static uint8_t gc_escc_read(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return escc_aperture_read(gc->core.scc, win_off, false);
}
static uint8_t gc_escc_peek(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return escc_aperture_read(gc->core.scc, win_off, true);
}
static void gc_escc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    (void)addr;
    if (!escc_aperture_write(&gc->escc_dma, win_off, value))
        LOG(1, "ESCC +$%03X = $%02X (not a channel register; ignored)", win_off, value);
}

// SWIM3: sixteen byte-wide registers on $10 centres (swim3.c).
static uint8_t gc_swim3_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return tnt_swim3_read(((tnt_gc_t *)owner)->fdc, win_off);
}
static uint8_t gc_swim3_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return tnt_swim3_peek(((tnt_gc_t *)owner)->fdc, win_off);
}
static void gc_swim3_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    tnt_swim3_write(((tnt_gc_t *)owner)->fdc, win_off, value);
}

// MESH, the internal-bus SCSI controller.
static uint8_t gc_mesh_read(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return mesh_read(gc->mesh, win_off);
}
static uint8_t gc_mesh_peek(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    return mesh_peek(gc->mesh, win_off);
}
static void gc_mesh_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    (void)addr;
    mesh_write(gc->mesh, win_off, value);
}

// The GBUS blocks (the Ethernet address PROM + MP doorbell, Board Register
// 2): gbus.c decodes them by island offset, which is the bus address here.
static uint8_t gc_gbus_read(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)win_off;
    return tnt_gbus_read8(gc->gbus, addr);
}
static uint8_t gc_gbus_peek(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)win_off;
    return tnt_gbus_peek8(gc->gbus, addr);
}
static void gc_gbus_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    (void)win_off;
    tnt_gbus_write8(gc->gbus, addr, value);
}

// Byte j of the little-endian BoxID register (the ROM reads it both as lwbrx
// and byte-wise).  On the Network Servers this is Board Register 1 and the
// ROM reads bytes +0 and +1 only.
static uint8_t gc_boxid_read8(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)addr;
    uint8_t b = le_lane8(tnt_gc_boxid(gc), win_off);
    LOG(4, "BoxID byte read +%u -> $%02X", win_off & 3u, b);
    return b;
}

// The RAMDAC cells: RaDACal behind Control, or the Catalyst board's DACula
// (the video chip's tnt_dac_ops_t, joined by the board's connect).
static uint8_t gc_ramdac_read(tnt_gc_t *gc, uint32_t off) {
    return gc->dac->read(gc->dac_chip, off);
}
static uint8_t gc_ramdac_peek(tnt_gc_t *gc, uint32_t off) {
    return gc->dac->peek(gc->dac_chip, off);
}
static void gc_ramdac_write(tnt_gc_t *gc, uint32_t off, uint8_t value) {
    gc->dac->write(gc->dac_chip, off, value);
}
BOARD_IO_AT_READ(gc_rad_read, tnt_gc_t, gc_ramdac_read)
BOARD_IO_AT_READ(gc_rad_peek, tnt_gc_t, gc_ramdac_peek)
BOARD_IO_AT_WRITE(gc_rad_write, tnt_gc_t, gc_ramdac_write)

// GBUS device 3: the ANS front-panel LCD and timebase enable (lcd.c).
static uint8_t gc_lcd_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return tnt_lcd_read8(((tnt_gc_t *)owner)->lcd, win_off);
}
static void gc_lcd_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    tnt_lcd_write8(((tnt_gc_t *)owner)->lcd, win_off, value);
}

// The NVRAM bank-select port reads back the selected bank.
static uint8_t gc_nvport_read(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    (void)win_off, (void)addr;
    return gc->nvram_bank;
}

// The bank-select port is ONE byte-wide cell on the $10 centre.
// Load-bearing: the ROM's XPRam trap path selects the bank with a 16-bit
// write of the byte-swapped bank number (ROM $FFC5831E, `move.w` of
// bank<<8) — the bus splits it into the +$1D000 byte (the bank) and a
// +$1D001 byte ($00) that lands on NO cell.  A model that latches the
// off-centre byte clobbers the bank back to 0 and every trap-path PRAM read
// serves bank 0 — the T12 "XPRAM $77 reads 0" wall.
static void gc_nvport_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    (void)addr;
    if ((win_off & 0xFu) == 0)
        gc->nvram_bank = value;
    else
        LOG(1, "NVRAM bank-port off-centre byte +$%03X = $%02X ignored", win_off, value);
}

// The NVRAM data window: byte j at +j*$10 of the selected bank.
BOARD_IO_AT_READ(gc_nvdata_read, tnt_gc_t, nvram_read)
BOARD_IO_AT_WRITE(gc_nvdata_write, tnt_gc_t, nvram_write)

// Grand Central's byte-wide island map.  The little-endian longword blocks
// (the interrupt registers, AWACS) answer 32-bit cycles only (gc_access32);
// a byte cycle there falls to the unmapped value like any other hole.  No
// bus penalty on any row (the island is untimed).  The legacy SCC aperture is
// +0 bCtl / +2 aCtl / +4 bData / +6 aData: the low offset bits carry the
// chip's A/B and D/C pins directly, so it is a plain device route.
//
//   base         end                  device           pen xform  rd wr  read_fn  write_fn  name
static const board_io_range_t gc_io_ranges[] = {
    {OFF_DBDMA, OFF_DBDMA_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "dbdma", .read_at = gc_dbdma_read8,
     .write_at = gc_open_write},
    {OFF_SCSI0, OFF_SCSI0 + 0x1000u, 0, 0, BOARD_IO_STRIDE_16, NULL, NULL, "scsi0", .read_at = gc_scsi_read,
     .write_at = gc_scsi_write, .peek_at = gc_scsi_peek},
    {OFF_MACE, OFF_MACE + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mace", .read_at = gc_mace_read,
     .write_at = gc_mace_write, .peek_at = gc_mace_peek},
    {OFF_SCCLEG, OFF_SCCLEG + 0x1000u, BOARD_DEV_SCC, 0, BOARD_IO_REG, NULL, NULL, "scc_legacy", .reg_shift = 1,
     .reg_mask = 3},
    {OFF_ESCC, OFF_ESCC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "escc", .read_at = gc_escc_read,
     .write_at = gc_escc_write, .peek_at = gc_escc_peek},
    {OFF_SWIM3, OFF_SWIM3 + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "swim3", .read_at = gc_swim3_read,
     .write_at = gc_swim3_write, .peek_at = gc_swim3_peek},
    // VIA1/Cuda: 16 regs at stride $200 span the 8 KB window
    {OFF_VIA, OFF_VIA + 0x2000u, BOARD_DEV_VIA1, 0, BOARD_IO_REG, NULL, NULL, "via1", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0},
    {OFF_MESH, OFF_MESH + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mesh", .read_at = gc_mesh_read,
     .write_at = gc_mesh_write, .peek_at = gc_mesh_peek, .present = gc_has_mesh},
    {OFF_EPROM, OFF_EPROM + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "eprom", .read_at = gc_gbus_read,
     .write_at = gc_gbus_write, .peek_at = gc_gbus_peek, .present = gc_has_gbus},
    {OFF_BOXID, OFF_BOXID + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "boxid", .read_at = gc_boxid_read8,
     .write_at = gc_open_write},
    {OFF_RADACAL, OFF_RADACAL + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "radacal", .read_at = gc_rad_read,
     .write_at = gc_rad_write, .peek_at = gc_rad_peek},
    {OFF_LCDGB, OFF_LCDGB + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "lcd", .read_at = gc_lcd_read,
     .write_at = gc_lcd_write, .present = gc_has_gbus},
    {OFF_NVPORT, OFF_NVPORT + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "nvram_port", .read_at = gc_nvport_read,
     .write_at = gc_nvport_write},
    {OFF_BREG2, OFF_BREG2 + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "breg2", .read_at = gc_gbus_read,
     .write_at = gc_gbus_write, .peek_at = gc_gbus_peek, .present = gc_has_gbus},
    {OFF_NVDATA, OFF_NVDATA + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "nvram_data", .read_at = gc_nvdata_read,
     .write_at = gc_nvdata_write},
    {0}, // sentinel: end == 0
};

// The island's byte decode on Grand Central (its construct; the unit test's
// fixture).
void tnt_gc_io_install(tnt_gc_t *gc, config_t *cfg) {
    board_io_install_table(&gc->io, cfg, gc_io_ranges, TNT_GC_ISLAND_SIZE - 1u, 0);
    board_io_set_owner(&gc->io, gc);
    board_io_mark_untimed(&gc->io);
}

uint8_t tnt_gc_read8(tnt_gc_t *gc, uint32_t offset) {
    return board_io_direct_read_uint8(&gc->io, offset);
}

uint8_t tnt_gc_peek8(tnt_gc_t *gc, uint32_t offset) {
    return board_io_direct_peek_uint8(&gc->io, offset);
}

void tnt_gc_write8(tnt_gc_t *gc, uint32_t offset, uint8_t value) {
    board_io_direct_write_uint8(&gc->io, offset, value);
}

// 32-bit access: the LE register blocks.  `value` at this boundary is the
// big-endian bus view; TNT_LE32 recovers the little-endian register value
// the guest composed with stwbrx (and vice versa on reads).
static uint32_t gc_access32(tnt_gc_t *gc, uint32_t offset, bool peek) {
    if (offset >= OFF_INTS && offset < OFF_INTS + 0x10u)
        return TNT_LE32(int_read(gc, offset));
    if (offset >= OFF_DBDMA && offset < OFF_DBDMA_END) {
        // DBDMA channel n at +$8000+n*$100; registers are LE longwords.
        int chan = (int)((offset - OFF_DBDMA) >> 8);
        return TNT_LE32(dbdma_reg_read(gc->dbdma, chan, offset & 0xFFu));
    }
    if ((offset & 0x1F000u) == OFF_AWACS)
        return TNT_LE32(tnt_awacs_read32(gc->snd, offset - OFF_AWACS));
    if ((offset & 0x1F000u) == OFF_BOXID) {
        LOG(4, "BoxID read -> $%08X", tnt_gc_boxid(gc));
        return TNT_LE32(tnt_gc_boxid(gc));
    }
    // The Network Server's GBUS blocks: Board Register 2 (a little-endian
    // halfword like BoxID) and the Ethernet PROM's byte cells.
    if (gc->desc->has_gbus && ((offset & 0x1F000u) == OFF_BREG2 || (offset & 0x1F000u) == OFF_EPROM))
        return peek ? tnt_gbus_peek32(gc->gbus, offset) : tnt_gbus_read32(gc->gbus, offset);
    // The NVRAM data window's byte cells answering a longword cycle.  The
    // production ANS ROM reads them this way; a byte-wide cell on this
    // big-endian bus drives lane 0, which is the MOST significant byte of
    // the longword.  Gated on the board because no Macintosh TNT ROM has
    // ever been observed issuing the cycle, and widening their decode
    // without a TNT ladder run to prove it would be a blind change.
    if (gc->desc->has_gbus && (offset & 0x1F000u) == OFF_NVDATA)
        return (uint32_t)nvram_read(gc, offset - OFF_NVDATA) << 24;
    // GBUS device 3 answers a longword through the byte lanes its 16-bit
    // path uses: the halfword registers on lanes 0-1, the byte ports on 0.
    if (gc->desc->has_gbus && (offset & 0x1F000u) == OFF_LCDGB) {
        uint32_t off = offset - OFF_LCDGB;
        uint32_t v = (uint32_t)tnt_lcd_read8(gc->lcd, off) << 24;
        if (off & 0x20u)
            v |= (uint32_t)tnt_lcd_read8(gc->lcd, off + 1) << 16;
        return v;
    }
    LOG(1, "long read of unwired island offset +$%05X", offset);
    return 0;
}

uint32_t tnt_gc_read32(tnt_gc_t *gc, uint32_t offset) {
    return gc_access32(gc, offset, false);
}

uint32_t tnt_gc_peek32(tnt_gc_t *gc, uint32_t offset) {
    return gc_access32(gc, offset, true);
}

void tnt_gc_write32(tnt_gc_t *gc, uint32_t offset, uint32_t value) {
    if (offset >= OFF_INTS && offset < OFF_INTS + 0x10u) {
        int_write(gc, offset, TNT_LE32(value));
        return;
    }
    if (offset >= OFF_DBDMA && offset < OFF_DBDMA_END) {
        int chan = (int)((offset - OFF_DBDMA) >> 8);
        dbdma_reg_write(gc->dbdma, chan, offset & 0xFFu, TNT_LE32(value));
        return;
    }
    if ((offset & 0x1F000u) == OFF_AWACS) {
        tnt_awacs_write32(gc->snd, offset - OFF_AWACS, TNT_LE32(value));
        return;
    }
    if ((offset & 0x1F000u) == OFF_NVPORT) {
        // POST selects the NVRAM bank with a 32-bit stwbrx of the bank
        // number (the shipping ROM's logging helper does exactly this).
        gc->nvram_bank = (uint8_t)TNT_LE32(value);
        return;
    }
    if (gc->desc->has_gbus && (offset & 0x1F000u) == OFF_LCDGB) {
        uint32_t off = offset - OFF_LCDGB; // the same lanes as the read
        tnt_lcd_write8(gc->lcd, off, (uint8_t)(value >> 24));
        if (off & 0x20u)
            tnt_lcd_write8(gc->lcd, off + 1, (uint8_t)(value >> 16));
        return;
    }
    LOG(1, "long write of unwired island offset +$%05X = $%08X", offset, value);
}
// ============================================================
// Grand Central island interface ($F3000000, 128 KB)
// ============================================================
// The island mixes byte-wide cells ($10/$200 centres) with 32-bit
// little-endian registers; grand_central.c dispatches by block.  16-bit
// access is not a natural size for anything in the chip — decompose into
// bytes, big-endian, matching what the bus would deliver.

//
// The island is PCI pass-through memory behind Bandit 1, mapped directly
// here for speed — so Bandit 1's byte-lane mode (bandit.c, pci.h) has to
// be applied at this edge exactly as the bus windows apply it: with the
// lanes reversed an N-byte access at offset o is the straight access at
// o ^ (8-N) with its bytes reversed.

// Is Bandit 1 reversing its lanes right now?
static inline bool gc_lanes_reversed(const tnt_gc_t *gc) {
    return pci_bus_lane_reverse(gc->bus);
}

static uint8_t gc_read8(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    if (gc_lanes_reversed(gc))
        offset ^= 7u;
    return tnt_gc_read8(gc, offset);
}

static uint8_t gc_peek8(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    if (gc_lanes_reversed(gc))
        offset ^= 7u;
    return tnt_gc_peek8(gc, offset);
}

static uint16_t gc_peek16(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    bool rev = gc_lanes_reversed(gc);
    if (rev)
        offset ^= 6u;
    uint16_t v = (uint16_t)((tnt_gc_peek8(gc, offset) << 8) | tnt_gc_peek8(gc, offset + 1));
    return rev ? __builtin_bswap16(v) : v;
}

static uint32_t gc_peek32(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    if (!gc_lanes_reversed(gc))
        return tnt_gc_peek32(gc, offset);
    return __builtin_bswap32(tnt_gc_peek32(gc, offset ^ 4u));
}

static void gc_write8(void *ctx, uint32_t offset, uint8_t value) {
    tnt_gc_t *gc = ctx;
    if (gc_lanes_reversed(gc))
        offset ^= 7u;
    tnt_gc_write8(gc, offset, value);
}

static uint16_t gc_read16(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    bool rev = gc_lanes_reversed(gc);
    if (rev)
        offset ^= 6u;
    uint16_t v = (uint16_t)((tnt_gc_read8(gc, offset) << 8) | tnt_gc_read8(gc, offset + 1));
    return rev ? __builtin_bswap16(v) : v;
}

static void gc_write16(void *ctx, uint32_t offset, uint16_t value) {
    tnt_gc_t *gc = ctx;
    if (gc_lanes_reversed(gc)) {
        offset ^= 6u;
        value = __builtin_bswap16(value);
    }
    tnt_gc_write8(gc, offset, (uint8_t)(value >> 8));
    tnt_gc_write8(gc, offset + 1, (uint8_t)value);
}

static uint32_t gc_read32(void *ctx, uint32_t offset) {
    tnt_gc_t *gc = ctx;
    if (!gc_lanes_reversed(gc))
        return tnt_gc_read32(gc, offset);
    return __builtin_bswap32(tnt_gc_read32(gc, offset ^ 4u));
}

static void gc_write32(void *ctx, uint32_t offset, uint32_t value) {
    tnt_gc_t *gc = ctx;
    if (!gc_lanes_reversed(gc))
        tnt_gc_write32(gc, offset, value);
    else
        tnt_gc_write32(gc, offset ^ 4u, __builtin_bswap32(value));
}

// ============================================================
// DBDMA hooks — guest-physical movers + the channel interrupt line
// ============================================================
// Bus-master DMA: RAM is moved through the host backing store directly
// (descriptors and data buffers live there); anything outside RAM (a
// STORE_QUAD/LOAD_QUAD aimed at a device register) goes through the
// bus's slow path byte by byte.  The CPU MMU is deliberately not in the
// path (the sonic/psc memory-hook precedent).

// The DBDMA port: host memory by memcpy, everything else through the bus.  NOT
// dma_mem_port_physical, which resolves host memory only and reads device
// space as zero (dma_mem.h).
//
// The engine is a bus master behind Bandit 1, so its traffic crosses the
// same reversed lanes as the CPU's when the bridge is in little-endian
// mode: PCI byte n of the transfer is host byte n^7.  The RAM fast path
// stays a memcpy in the straight case; the reversed case walks bytes (the
// XOR never leaves the aligned 8-byte group, so a block inside RAM stays
// inside RAM).
// One page run at a time, resolved through the page table the memory
// controller programs (Hammerhead's bank decode), never by assuming RAM is
// host-identity: host memory by memcpy, anything else through the bus.
static void tnt_dbdma_mem_move(tnt_gc_t *gc, uint32_t phys, uint8_t *buf, uint32_t len, bool write) {
    bool rev = gc_lanes_reversed(gc);
    const uint32_t pmask = MEM_PAGE_SIZE - 1u;
    for (uint32_t i = 0; i < len;) {
        uint32_t p = phys + i;
        uint32_t off = p & pmask;
        uint32_t run = MEM_PAGE_SIZE - off;
        if (run > len - i)
            run = len - i;
        const page_entry_t *pe = memory_phys_page(p >> MEM_PAGE_SHIFT);
        uint8_t *host = pe ? (write ? pe->host_wr : pe->host_rd) : NULL;
        if (host && !rev) {
            if (write) {
                memory_host_written(host + off, run); // bus-master DMA over cached code
                memcpy(host + off, buf + i, run);
            } else {
                memcpy(buf + i, host + off, run);
            }
        } else if (host) {
            // Reversed lanes keep each byte within its aligned doubleword,
            // so the run's bytes stay inside this page.
            if (write) {
                uint32_t lo = off & ~7u;
                uint32_t hi = (off + run + 7u) & ~7u;
                memory_host_written(host + lo, (hi > MEM_PAGE_SIZE ? MEM_PAGE_SIZE : hi) - lo);
                for (uint32_t j = 0; j < run; j++)
                    host[(off + j) ^ 7u] = buf[i + j];
            } else {
                for (uint32_t j = 0; j < run; j++)
                    buf[i + j] = host[(off + j) ^ 7u];
            }
        } else {
            for (uint32_t j = 0; j < run; j++) {
                uint32_t a = rev ? ((p + j) ^ 7u) : (p + j);
                if (write)
                    memory_write_uint8_slow(a, buf[i + j]);
                else
                    buf[i + j] = memory_read_uint8_slow(a);
            }
        }
        i += run;
    }
}

static void tnt_dbdma_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    tnt_dbdma_mem_move(ctx, phys, buf, len, false);
}

static void tnt_dbdma_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    tnt_dbdma_mem_move(ctx, phys, (uint8_t *)buf, len, true);
}

// Scalar access (STORE_QUAD/LOAD_QUAD): RAM as the block path; a device
// register as ONE access of the command's width through the bus, the way
// the bridge presents it.  Reversed lanes move an aligned 2- or 4-byte
// unit to the mirrored slot of its doubleword with its bytes reversed.
static void tnt_dbdma_mem_write1(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    tnt_gc_t *gc = ctx;
    if (memory_phys_host(phys, NULL) || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4];
        for (unsigned i = 0; i < width; i++)
            buf[i] = (uint8_t)(value >> ((width - 1 - i) * 8));
        tnt_dbdma_mem_write(ctx, phys, buf, width);
        return;
    }
    bool rev = gc_lanes_reversed(gc);
    if (width == 2)
        memory_write_uint16_slow(rev ? phys ^ 6u : phys, rev ? __builtin_bswap16((uint16_t)value) : (uint16_t)value);
    else
        memory_write_uint32_slow(rev ? phys ^ 4u : phys, rev ? __builtin_bswap32(value) : value);
}

static uint32_t tnt_dbdma_mem_read1(void *ctx, uint32_t phys, unsigned width) {
    tnt_gc_t *gc = ctx;
    if (memory_phys_host(phys, NULL) || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4] = {0, 0, 0, 0};
        tnt_dbdma_mem_read(ctx, phys, buf, width);
        uint32_t v = 0;
        for (unsigned i = 0; i < width; i++)
            v = (v << 8) | buf[i];
        return v;
    }
    bool rev = gc_lanes_reversed(gc);
    if (width == 2) {
        uint16_t v = memory_read_uint16_slow(rev ? phys ^ 6u : phys);
        return rev ? __builtin_bswap16(v) : v;
    }
    uint32_t v = memory_read_uint32_slow(rev ? phys ^ 4u : phys);
    return rev ? __builtin_bswap32(v) : v;
}

// Channel completion -> Grand Central interrupt n (== channel n), an
// edge event into the fabric.
// A DBDMA channel interrupt is a LEVEL, not a pulse: the channel holds
// its request asserted — visible in Grand Central's Levels register —
// until the host acknowledges it through the interrupt-clear register.
// That is the only way Mac OS can see one at all: the NanoKernel's
// ExtIntHandlerTNT classifies from Levels & Mask and never reads Events,
// so a completion raised as a one-shot event reached the 68k side never.
// The shipping sound driver shows the contract from the other end: it
// acknowledges channel 8 (clear $100) before it starts a program, and
// its completion handler acknowledges again — with a pulse model those
// acknowledges cleared nothing, the handler never ran after the first
// program parked, and every sound after the firmware beep was silence.
static void tnt_dbdma_irq(void *ctx, uint32_t chan) {
    tnt_gc_set_source(ctx, (int)chan, true);
}

// 53C94 /IRQ -> Grand Central interrupt 12 (level; 68k IPL 2).
// MESH's interrupt line goes to Grand Central's MESH source; its DBDMA data
// phases go to channel 10.  Both used to be reached from inside the model.
static void tnt_mesh_irq(void *ctx, bool level) {
    tnt_gc_set_source(ctx, TNT_INT_MESH, level);
}

static void tnt_mesh_dbdma_kick(void *ctx, uint32_t word) {
    (void)word;
    tnt_gc_t *gc = ctx;
    dbdma_kick(gc->dbdma, 10);
}

// MESH's interrupt bits changed, and with them channel 10's s-bits: a
// command held by a WAIT on them re-evaluates.  Only a waiting channel is
// kicked -- a data command's own pacing stays with tnt_mesh_dbdma_kick.
static void tnt_mesh_dbdma_status(void *ctx, uint32_t word) {
    (void)word;
    tnt_gc_t *gc = ctx;
    if (dbdma_waiting(gc->dbdma, 10))
        dbdma_kick(gc->dbdma, 10);
}

static void tnt_scsi96_irq(void *context, bool active) {
    tnt_gc_t *gc = context;
    tnt_gc_set_source(gc, TNT_INT_SCSI0, active);
}

// DBDMA channel-0 device port for the 53C94: the classic DREQ-gated
// pseudo-DMA byte stream.  A channel that ran before the chip raised DREQ
// stalls; the 53C94's register write that raises it kicks the channel
// again (grand_central.c).
static int tnt_scsi0_port_in(void *ctx, uint8_t *buf, int len) {
    tnt_gc_t *gc = ctx;
    int n = 0;
    while (n < len && scsi_53c96_dreq(gc->scsi96))
        buf[n++] = scsi_53c96_pdma_read8(gc->scsi96);
    return n;
}

static int tnt_scsi0_port_out(void *ctx, const uint8_t *buf, int len) {
    tnt_gc_t *gc = ctx;
    int n = 0;
    while (n < len && scsi_53c96_dreq(gc->scsi96))
        scsi_53c96_pdma_write8(gc->scsi96, buf[n++]);
    return n;
}

// The 53C94's DREQ, wired to channel 0's device status bit s5: the SCSI
// Manager's HAL polls it (a byte read of channelStatus) to learn that a DMA
// select has reached the command phase and wants the CDB.
#define TNT_SCSI0_SBIT_DREQ 0x20u

static uint8_t tnt_scsi0_port_s_bits(void *ctx) {
    tnt_gc_t *gc = ctx;
    return scsi_53c96_dreq(gc->scsi96) ? TNT_SCSI0_SBIT_DREQ : 0;
}

static void tnt_scsi0_port_init(tnt_gc_t *gc) {
    dbdma_port_t port = {
        .out = tnt_scsi0_port_out,
        .in = tnt_scsi0_port_in,
        .s_bits = tnt_scsi0_port_s_bits,
        .ctx = gc,
    };
    *dbdma_chan_port(gc->dbdma, 0) = port;
}

// The NVRAM part is NON-VOLATILE: an 8 KB store whose content survives
// power cycles, and it does so here for the hardware's own reason --
// machine.restart (the power switch) and machine.reset never destroy the
// machine, so the part is simply never touched.  A new machine
// (machine.boot) gets a new part; nothing carries a store
// across a teardown.  That rule is the fix for #112: the store used to ride
// a process-lifetime holder across every teardown, and a run stopped part-
// way through Open Firmware's format of a blank store left it torn.
//
// A new Macintosh board's part is not blank: it holds the store its own
// firmware formats (of_nvram.h) -- a valid Open Firmware partition and the
// ROM's parameter RAM defaults -- so the firmware skips its format pass and
// the FIRST boot can match a boot driver (XPRAM $77 "Default OS" = 1) and
// reach the startup volume.  On a blank store it could not: the format
// clears the PRAM partition, and only the second boot found a disk.
//
// The Network Server still starts blank.  Its firmware versions and their
// defaults are not characterised, and its POST caches the DIMM sizing in
// the store; rows that need the second boot (suite-ans's ans500-diag-floppy)
// take it with machine.restart.  The store is an nvram8k object
// (gc.nvram) built in that state; a checkpoint restore loads over it.

// Clear the non-volatile store -- what pulling the battery does: the store
// goes back to what a new board carries (above).
//
// Apple, Network Server Hardware Developer Notes, §2.7: "Removal of a
// battery from the Main Logic Board will reset all parameter and NVRAM to
// default values."  It is the machine's own documented way back to a virgin
// configuration, and it is a real need rather than a test convenience: the
// ROM caches its DIMM sizing and its Open Firmware environment in there, so
// a store written by one model is not necessarily meaningful to another.
void tnt_nvram_clear(tnt_gc_t *gc) {
    nvram8k_clear(object_data(gc->nvram_object));
    LOG(2, "NVRAM cleared (battery removed)");
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// Grand Central's DBDMA engine; Grand Central attaches its memory port and its
// interrupt.  No device ports yet: each datapath registers its port as it
// lands; until then a channel's data commands stall honestly.
static void *tnt_dbdma_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return dbdma_init(DBDMA_CHANNELS_GRAND_CENTRAL);
}
static void tnt_dbdma_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dbdma_delete(state);
}
static const object_build_ops_t tnt_dbdma_build = {.construct = tnt_dbdma_construct, .destroy = tnt_dbdma_destroy};

// The on-board MACE (a mace_class object); Grand Central wires its interrupt and
// its channels.
static void *tnt_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return mace_init();
}
static void tnt_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    mace_delete(state);
}
static const object_build_ops_t tnt_mace_build = {.construct = tnt_mace_construct, .destroy = tnt_mace_destroy};

// Its cells, in the order they are built: the store, the DBDMA engine (eleven
// channels), the internal SuperDrive behind SWIM3 (the shared floppy module
// owns the drive and media, the shared SWIM3 model the chip; no memory map of
// its own: the island decodes it), the Network Server's GBUS island and
// front-panel LCD or the Macintosh boards' MACE, the AWACS sound face on
// channel 8 (Open Firmware's beep is the first exerciser, long before the
// 68k chime), and SCSI: the 53C94 in Curio (25 MHz, the OF clock-frequency;
// DBDMA channel 0 is its bus master) and, on the Macintosh boards with one,
// MESH.  hd= media land on the MESH internal bus where there is one,
// scsi[1] (boot disks are internal on the real machines), and the 53C94
// drives scsi[0], the internal CD-ROM drive and the external DB-25 chain ("a
// SCSI bus for external SCSI devices and for the internal CD-ROM drive",
// Power Macintosh 7500/8500 Developer Note, S3).  The Catalyst board (7200)
// has no MESH and so one bus: the 53C94 drives scsi[0] itself ("One bus, 5
// MB per sec. transfer rates for internal and external SCSI devices", Power
// Macintosh 7200 Developer Note, Table 1-1).  The Network Servers' 53C94
// drives an empty bus of its own (scsi[0], no bays): every select times
// out, the empty-chain presentation.
static void gc_build_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const tnt_board_desc_t *bd = (const tnt_board_desc_t *)p->profile->board;
    // A new Macintosh board's store holds its firmware's format; the Network
    // Server's starts blank (tnt_nvram_clear)
    object_emit_child(e, "nvram", &nvram8k_class,
                      &(nvram8k_params_t){.defaults = &of_nvram_defaults_tnt, .blank = bd->kind != TNT_BOARD_MAC});
    object_emit_with(e, "dma", &dbdma_class, &tnt_dbdma_build, 0, NULL);
    int drives = p->floppies;
    object_emit_with(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3), floppy_class_for(FLOPPY_TYPE_SWIM3)->build,
                     sizeof(floppy_params_t), &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, "board.pci_bridge[0].gc.floppy", "fdc", &tnt_fdc_class, NULL);
    if (bd->has_gbus) {
        object_emit_child(e, "gbus", &tnt_gbus_class, NULL);
        object_emit_child(e, "lcd", &tnt_lcd_class, NULL);
    }
    // MACE on every board, the Network Servers' included (their tree has
    // /mace@11000, which AIX binds).
    object_emit_with(e, "ethernet", &mace_class, &tnt_mace_build, 0, NULL);
    object_emit_with(e, "sound", sound_class_named("davbus"), &tnt_awacs_build_ops, 0, NULL);
    object_emit_entry_with(e, "scsi", 0, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                           &(machine_scsi_params_t){.ncr53c96_hz = 25000000, .bus_master = true}); // DBDMA channel 0
    if (bd->kind == TNT_BOARD_MAC && bd->has_mesh)
        object_emit_entry_with(e, "scsi", 1, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                               &(machine_scsi_params_t){.mesh = true});
}

// The register file at power-on over its store, the typed pointers to its
// cells, its island decode (the VIA and SCC rows once the root hands them
// over) and the island's window at $F3000000.
static void *gc_build_construct(struct object *self, const void *params, config_t *cfg) {
    tnt_gc_t *gc = calloc(1, sizeof *gc);
    if (!gc)
        return NULL;
    gc->desc = tnt_board(cfg);
    gc->machine = cfg;
    gc->cpu = cfg->ppc;
    gc->map = cfg->memory_map;
    gc->nvram_object = machine_built_node(cfg, self, "nvram");
    gc->nvram = ((nvram8k_t *)machine_built_child(cfg, self, "nvram"))->bytes;
    // The configuration's records in the store it holds (non-volatile: a
    // load replaces them)
    tnt_nvram_seed(gc->nvram, params);
    gc->dbdma = machine_built_child(cfg, self, "dma");
    gc->floppy = machine_built_child(cfg, self, "floppy");
    gc->fdc = machine_built_child(cfg, self, "fdc");
    gc->mace = machine_built_child(cfg, self, "ethernet");
    gc->gbus = machine_built_child(cfg, self, "gbus");
    gc->lcd = machine_built_child(cfg, self, "lcd");
    gc->snd = machine_built_child(cfg, self, "sound");
    gc->scsi96 = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 0)));
    if (gc->desc->kind == TNT_BOARD_MAC)
        gc->mesh = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 1)));
    tnt_gc_reset(gc);
    tnt_gc_io_install(gc, cfg);
    gc->interface.read_uint8 = gc_read8;
    gc->interface.read_uint16 = gc_read16;
    gc->interface.read_uint32 = gc_read32;
    gc->interface.write_uint8 = gc_write8;
    gc->interface.write_uint16 = gc_write16;
    gc->interface.write_uint32 = gc_write32;
    gc->interface.peek_uint8 = gc_peek8;
    gc->interface.peek_uint16 = gc_peek16;
    gc->interface.peek_uint32 = gc_peek32;
    memory_map_add(cfg->memory_map, TNT_GC_BASE, TNT_GC_ISLAND_SIZE, "Grand Central", &gc->interface, gc);
    object_set_order(self, OBJ_ORDER_IO_CONTROLLER);
    return gc;
}

// Its cells' wiring: the 53C94's and MESH's interrupts, MESH's DBDMA kicks
// and its channel-10 port, the 53C94's pseudo-DMA port on channel 0, the
// DBDMA engine's memory port and interrupts, the floppy on channel 1, the
// MACE's and the AWACS cell's channels, and the GBUS island's registers.
static void gc_build_connect(struct object *self, config_t *cfg) {
    tnt_gc_t *gc = machine_built_state(cfg, self);
    line_connect(scsi_53c96_irq_line(gc->scsi96), tnt_scsi96_irq, gc, NULL);
    // MESH is a Macintosh-only cell.  The Network Servers deleted it — two
    // 53C825A PCI controllers carry the internal fast/wide buses instead —
    // so the board flag gates construction, the island decode and DBDMA
    // channel 10, which simply goes unused there along with TNT_INT_MESH.
    if (gc->mesh) {
        line_connect(mesh_irq_line(gc->mesh), tnt_mesh_irq, gc, NULL);
        pulse_connect(mesh_dbdma_kick(gc->mesh), tnt_mesh_dbdma_kick, gc);
        pulse_connect(mesh_dbdma_status_kick(gc->mesh), tnt_mesh_dbdma_status, gc);
        dbdma_port_t mesh_port = {
            .out = mesh_port_out,
            .in = mesh_port_in,
            .s_bits = mesh_dbdma_s_bits,
            // MESH pops straight off the SCSI bus, so it never returns
            // short and the channel would run a whole transfer inside one
            // register store; the burst makes it yield and MESH's own pump
            // kicks it back on the bus's cadence.
            .burst = MESH_DMA_BURST,
            .ctx = gc->mesh,
        };
        *dbdma_chan_port(gc->dbdma, 10) = mesh_port;
    }
    tnt_scsi0_port_init(gc); // DBDMA ch-0 port (53C94 pdma)
    static const dma_mem_port_t dbdma_port = {
        .read = tnt_dbdma_mem_read1,
        .write = tnt_dbdma_mem_write1,
        .read_block = tnt_dbdma_mem_read,
        .write_block = tnt_dbdma_mem_write,
    };
    dma_mem_port_t port = dbdma_port;
    port.ctx = gc;
    *dbdma_mem(gc->dbdma) = port;
    pulse_connect(dbdma_irq(gc->dbdma), tnt_dbdma_irq, gc);
    tnt_swim3_connect(gc);
    if (gc->mace)
        tnt_mace_connect(gc);
    tnt_awacs_connect(gc);
    if (gc->gbus) {
        gc->gbus->gc = gc;
        gc->lcd->gbus = gc->gbus;
    }
    consistency_add_check(cfg, tnt_gc_irq_consistent, gc, "Grand Central -> CPU external interrupt");
}

static void gc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

static const object_build_ops_t gc_build = {.children = gc_build_children,
                                            .construct = gc_build_construct,
                                            .connect = gc_build_connect,
                                            .destroy = gc_build_destroy};
