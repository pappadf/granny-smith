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

#include "common.h"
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
#include "machine_irq.h"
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

#include <stddef.h>
#include <stdio.h>
#include <string.h>

LOG_CLASS(grand_central, .role = "interrupt_router");

// The shared mac-io core is the chip's first member (macio.h).
_Static_assert(offsetof(tnt_gc_t, mio) == 0, "the mac-io core must come first");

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
#define OFF_BREG2     0x1E000u // Board Register 2: ANS environment (gbus.c) / the AV boards' TV-out sense
#define OFF_NVPORT    0x1D000u // NVRAM bank-select port
#define OFF_NVDATA    0x1F000u // NVRAM data window: byte j at +j*$10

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
// Board Register 2 on the AV boards ($F301E000, a little-endian halfword)
// ============================================================
// The TV-out jacks' plug sense, one bit per jack, pulled high while the jack
// is empty: bit 7 composite, bit 6 S-video.  Apple's Control driver
// (.Display_Video_Apple_Control in the shipping ROMs) loads the halfword
// with lhzx and masks it with $C000 (the bus view); both bits set means no
// television, and it then never gives the "sixty6" node the "canRun"
// property without which the TV-out driver refuses to open.  Reading 0 says
// two televisions are plugged in, and Mac OS extends the desktop onto a
// second 512x384 screen nobody can see.
#define BREG2_TV_NO_COMPOSITE 0x0080u
#define BREG2_TV_NO_SVIDEO    0x0040u
// No television is modeled, so both jacks are always empty.
#define BREG2_TV_EMPTY (BREG2_TV_NO_COMPOSITE | BREG2_TV_NO_SVIDEO)

// ============================================================
// Interrupt fabric
// ============================================================
// The controller is the shared mac-io one (ppc/macio.h), one bank of 32
// sources at +$20..$2C.  Grand Central's DBDMA channels 0-10 are sources
// 0-10.  The NanoKernel selects clear mode 1 with its $80000000 acknowledge
// on every interrupt; MkLinux and Rhapsody run in mode 0.  The mask gates
// the latch's OUTPUT and not just the latching, because a guest that masks a
// source has to be able to quiet it: AIX polls the fast/wide SCSI
// controllers and leaves their externals masked.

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
        LOG(5, "XPRAM write nv[$%04X] = $%02X (pc=%08X)", idx, value, ppc_get_pc(gc->mio.cpu));
    else
        LOG(4, "NVRAM write nv[$%04X] = $%02X (pc=%08X)", idx, value, ppc_get_pc(gc->mio.cpu));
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

static const irq_controller_ops_t gc_irq_ops = MACIO_IRQ_OPS("Grand Central");

static const member_t gc_members[] = {
    {.kind = MK_ATTR,
     .name = "control_depth",
     .doc = "The depth Control's driver saved in the NVRAM, in bpp (8/16/32; 0 = not saved yet), read at boot",
     .attr = {.type = VK_UINT, .get = tnt_gc_attr_control_depth, .set = tnt_gc_attr_control_depth_set}},
    MACIO_PIC_MEMBERS(&gc_irq_ops)
};

// Grand Central's interrupt block and NVRAM bank port, with its PCI header;
// its store is the nvram node's.
static void gc_life_save(void *obj, checkpoint_t *cp) {
    tnt_gc_t *gc = obj;
    macio_pic_save(&gc->mio, cp);
    CP_FIELD(system_write_checkpoint_data, cp, gc->nvram_bank);
    CP_FIELD(system_write_checkpoint_data, cp, gc->dev.cfg); // its PCI header
}
static void gc_life_load(void *obj, checkpoint_t *cp) {
    tnt_gc_t *gc = obj;
    macio_pic_load(&gc->mio, cp);
    CP_FIELD(system_read_checkpoint_data, cp, gc->nvram_bank);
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
    .n_members = GS_ARRAY_LEN(gc_members),
};

void tnt_gc_reset(tnt_gc_t *gc) {
    // Power-on: everything masked, nothing latched, mode 0.  NVRAM contents
    // are deliberately NOT touched — the store is non-volatile (tnt.c zeroes
    // it once at machine construction).
    macio_pic_reset(&gc->mio);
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
// (ppc/escc_dbdma.c).  Grand Central gives each SCC channel a transmit
// and a receive DBDMA channel: 4/5 for A, 6/7 for B.

void tnt_gc_take_core(tnt_gc_t *gc, const ppc_core_t *core, const char *model) {
    macio_take_core(&gc->mio, core, &scc_reg_port, core->scc, model);
}

// The interrupt lines into Grand Central (macio_via1_irq, macio_scc_irq):
// VIA1's aggregate IRQ -> 18 (level; the NanoKernel classifies it to 68k
// IPL 1); the ESCC cell's per-channel lines -> 15 (ch A) and 16 (ch B),
// separate sources (and separate device-tree interrupts), as on Heathrow.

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

// The 8500 and 8600 have the TV-out jacks.
static bool gc_has_tv_out(config_t *cfg) {
    return tnt_board(cfg)->has_tv_out;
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
    if (gc->mio.dbdma && scsi_53c96_dreq(gc->scsi96) && dbdma_active(gc->mio.dbdma, 0))
        dbdma_kick(gc->mio.dbdma, 0);
}

// MACE: thirty-two byte-wide registers on $10 centres (tnt_mace.c).
BOARD_IO_AT_READ(gc_mace_read, tnt_gc_t, tnt_mace_read)
BOARD_IO_AT_READ(gc_mace_peek, tnt_gc_t, tnt_mace_peek)
BOARD_IO_AT_WRITE(gc_mace_write, tnt_gc_t, tnt_mace_write)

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

// The Ethernet address PROM (device 9), Apple's layout (the Network Server
// hardware specification, section 4.6.1): bytes +$00-$50 the six address
// bytes, +$60 $AA ("normal bit ordering"), +$70 the inverted XOR of the
// seven bytes above, +$80-$D0 the address inverted, +$E0 $55 ("reverse
// bit ordering"), +$F0 the XOR of the seven above.  The address is Apple's
// 08:00:07 OUI with a fixed tail.
void tnt_eprom_fill(uint8_t cells[TNT_EPROM_CELLS]) {
    static const uint8_t mac[6] = {0x08u, 0x00u, 0x07u, 0x11u, 0x22u, 0x33u};
    uint8_t xsum = 0;
    for (int i = 0; i < 6; i++) {
        cells[i] = mac[i];
        cells[8 + i] = (uint8_t)~mac[i];
        xsum ^= mac[i];
    }
    cells[6] = 0xAAu;
    cells[14] = 0x55u;
    // Six inversions cancel, so both checksums are xsum ^ $55
    cells[7] = (uint8_t) ~(xsum ^ 0xAAu);
    cells[15] = (uint8_t)(xsum ^ 0x55u);
}

// The PROM's window: on the Network Servers the GBUS decodes it (the chip
// select doubles as the MP doorbell); on the Macintosh boards a cell on each
// $10 centre, anything off-centre or past the sixteenth cell $FF.
static uint8_t gc_eprom_cell(const tnt_gc_t *gc, uint32_t addr) {
    uint32_t cell = (addr & 0xFFFu) >> 4;
    if ((addr & 0xFu) != 0 || cell >= TNT_EPROM_CELLS)
        return 0xFF;
    return gc->eprom[cell];
}
static uint8_t gc_eprom_read(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    return gc->gbus ? gc_gbus_read(owner, win_off, addr) : gc_eprom_cell(gc, addr);
}
static uint8_t gc_eprom_peek(void *owner, uint32_t win_off, uint32_t addr) {
    tnt_gc_t *gc = owner;
    return gc->gbus ? gc_gbus_peek(owner, win_off, addr) : gc_eprom_cell(gc, addr);
}
static void gc_eprom_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    tnt_gc_t *gc = owner;
    if (gc->gbus)
        gc_gbus_write(owner, win_off, addr, value);
    else
        LOG(1, "Ethernet PROM write +$%05X = $%02X ignored", addr, value);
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

// The AV boards' Board Register 2: the TV-out plug sense.
static uint8_t gc_tv_sense_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)owner, (void)addr;
    return le_lane8(BREG2_TV_EMPTY, win_off);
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

// GBUS device 3: the ANS front-panel LCD and timebase enable (gbus.c
// decodes it).
static uint8_t gc_lcd_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return tnt_gbus_dev3_read8(((tnt_gc_t *)owner)->gbus, win_off);
}
static void gc_lcd_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    tnt_gbus_dev3_write8(((tnt_gc_t *)owner)->gbus, win_off, value);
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
    {OFF_DBDMA, OFF_DBDMA_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "dbdma", .read_at = macio_dbdma_read8,
     .write_at = gc_open_write},
    {OFF_SCSI0, OFF_SCSI0 + 0x1000u, 0, 0, BOARD_IO_STRIDE_16, NULL, NULL, "scsi0", .read_at = gc_scsi_read,
     .write_at = gc_scsi_write, .peek_at = gc_scsi_peek},
    {OFF_MACE, OFF_MACE + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mace", .read_at = gc_mace_read,
     .write_at = gc_mace_write, .peek_at = gc_mace_peek},
    {OFF_SCCLEG, OFF_SCCLEG + 0x1000u, BOARD_DEV_SCC, 0, BOARD_IO_REG, NULL, NULL, "scc_legacy", .reg_shift = 1,
     .reg_mask = 3},
    {OFF_ESCC, OFF_ESCC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "escc", .read_at = macio_escc_read,
     .write_at = macio_escc_write, .peek_at = macio_escc_peek},
    {OFF_SWIM3, OFF_SWIM3 + 0x1000u, 0, 0, BOARD_IO_STRIDE_16, NULL, NULL, "swim3", .read_at = macio_swim3_read,
     .write_at = macio_swim3_write, .peek_at = macio_swim3_peek},
    // VIA1/Cuda: 16 regs at stride $200 span the 8 KB window
    {OFF_VIA, OFF_VIA + 0x2000u, BOARD_DEV_VIA1, 0, BOARD_IO_REG, NULL, NULL, "via1", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0},
    {OFF_MESH, OFF_MESH + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mesh", .read_at = macio_mesh_read,
     .write_at = macio_mesh_write, .peek_at = macio_mesh_peek, .present = gc_has_mesh},
    {OFF_EPROM, OFF_EPROM + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "eprom", .read_at = gc_eprom_read,
     .write_at = gc_eprom_write, .peek_at = gc_eprom_peek},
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
    {OFF_BREG2, OFF_BREG2 + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "tv_sense", .read_at = gc_tv_sense_read,
     .write_at = gc_open_write, .present = gc_has_tv_out},
    {OFF_NVDATA, OFF_NVDATA + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "nvram_data", .read_at = gc_nvdata_read,
     .write_at = gc_nvdata_write},
    {0}, // sentinel: end == 0
};

// The island's byte decode on Grand Central (its construct; the unit test's
// fixture).
void tnt_gc_io_install(tnt_gc_t *gc, config_t *cfg) {
    board_io_install_table(&gc->mio.io, cfg, gc_io_ranges, TNT_GC_ISLAND_SIZE - 1u, 0);
    board_io_set_owner(&gc->mio.io, gc);
    board_io_mark_untimed(&gc->mio.io);
}

uint8_t tnt_gc_read8(tnt_gc_t *gc, uint32_t offset) {
    return board_io_direct_read_uint8(&gc->mio.io, offset);
}

uint8_t tnt_gc_peek8(tnt_gc_t *gc, uint32_t offset) {
    return board_io_direct_peek_uint8(&gc->mio.io, offset);
}

void tnt_gc_write8(tnt_gc_t *gc, uint32_t offset, uint8_t value) {
    board_io_direct_write_uint8(&gc->mio.io, offset, value);
}

// 32-bit access: the LE register blocks.  `value` at this boundary is the
// big-endian bus view; TNT_LE32 recovers the little-endian register value
// the guest composed with stwbrx (and vice versa on reads).
static uint32_t gc_access32(tnt_gc_t *gc, uint32_t offset, bool peek) {
    if (offset >= OFF_INTS && offset < OFF_INTS + 0x10u)
        return TNT_LE32(macio_pic_read(&gc->mio, 0, offset - OFF_INTS));
    if (offset >= OFF_DBDMA && offset < OFF_DBDMA_END) {
        // DBDMA channel n at +$8000+n*$100; registers are LE longwords.
        int chan = (int)((offset - OFF_DBDMA) >> 8);
        return TNT_LE32(dbdma_reg_read(gc->mio.dbdma, chan, offset & 0xFFu));
    }
    if ((offset & 0x1F000u) == OFF_AWACS)
        return TNT_LE32(davbus_read32(&gc->mio.snd->host, offset - OFF_AWACS));
    if ((offset & 0x1F000u) == OFF_BOXID) {
        LOG(4, "BoxID read -> $%08X", tnt_gc_boxid(gc));
        return TNT_LE32(tnt_gc_boxid(gc));
    }
    // The Network Server's GBUS blocks: Board Register 2 (a little-endian
    // halfword like BoxID) and the Ethernet PROM's byte cells.
    if (gc->desc->has_gbus && ((offset & 0x1F000u) == OFF_BREG2 || (offset & 0x1F000u) == OFF_EPROM))
        return peek ? tnt_gbus_peek32(gc->gbus, offset) : tnt_gbus_read32(gc->gbus, offset);
    if (gc->desc->has_tv_out && (offset & 0x1F000u) == OFF_BREG2)
        return TNT_LE32(BREG2_TV_EMPTY);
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
        uint32_t v = (uint32_t)tnt_gbus_dev3_read8(gc->gbus, off) << 24;
        if (off & 0x20u)
            v |= (uint32_t)tnt_gbus_dev3_read8(gc->gbus, off + 1) << 16;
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
        macio_pic_write(&gc->mio, 0, offset - OFF_INTS, TNT_LE32(value), true);
        return;
    }
    if (offset >= OFF_DBDMA && offset < OFF_DBDMA_END) {
        int chan = (int)((offset - OFF_DBDMA) >> 8);
        dbdma_reg_write(gc->mio.dbdma, chan, offset & 0xFFu, TNT_LE32(value));
        return;
    }
    if ((offset & 0x1F000u) == OFF_AWACS) {
        davbus_write32(&gc->mio.snd->host, offset - OFF_AWACS, TNT_LE32(value));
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
        tnt_gbus_dev3_write8(gc->gbus, off, (uint8_t)(value >> 24));
        if (off & 0x20u)
            tnt_gbus_dev3_write8(gc->gbus, off + 1, (uint8_t)(value >> 16));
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
    return macio_lanes_reversed(&gc->mio);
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
// The 53C94 on DBDMA channel 0
// ============================================================
// (The DBDMA engine's memory port, its completion interrupts, MESH on
// channel 10 and the SWIM3 on channel 1 are the shared mac-io core's:
// ppc/macio.c.  Grand Central's DBDMA completions are sources 0-10.)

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
    *dbdma_chan_port(gc->mio.dbdma, 0) = port;
}

// The NVRAM part is NON-VOLATILE: an 8 KB store whose content survives
// power cycles, and it does so here for the hardware's own reason --
// machine.restart (the power switch) and machine.reset never destroy the
// machine, so the part is simply never touched.  A new machine
// (machine.boot) gets a new part; nothing carries a store
// across a teardown, so a run stopped part-way through Open Firmware's format
// of a blank store cannot leave a torn store behind for the next one.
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

// The on-board MACE (a mace_class object); Grand Central wires its interrupt,
// its channels and its cable.
static void *tnt_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return mace_init();
}
// The cable is unplugged before the core goes
static void tnt_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    if (state)
        tnt_mace_unplug();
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
    object_emit_with(e, "dma", &dbdma_class, &macio_dbdma_build, sizeof(int), &(int){DBDMA_CHANNELS_GRAND_CENTRAL});
    int drives = p->floppies;
    object_emit_with(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3), floppy_class_for(FLOPPY_TYPE_SWIM3)->build,
                     sizeof(floppy_params_t), &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, "board.pci_bridge[0].gc.floppy", "fdc", &macio_fdc_class, NULL);
    if (bd->has_gbus) {
        object_emit_child(e, "gbus", &tnt_gbus_class, NULL);
        object_emit_child(e, "lcd", &tnt_lcd_class, NULL);
    }
    // MACE on every board, the Network Servers' included (their tree has
    // /mace@11000, which AIX binds).
    object_emit_with(e, "ethernet", &mace_class, &tnt_mace_build, 0, NULL);
    object_emit_with(e, "sound", sound_class_named("davbus"), &macio_sound_build, sizeof(macio_sound_params_t),
                     &(macio_sound_params_t){.out_chan = 8, .in_chan = 9, .screamer = false});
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
    gc->map = cfg->memory_map;
    gc->nvram_object = machine_built_node(cfg, self, "nvram");
    gc->nvram = ((nvram8k_t *)machine_built_child(cfg, self, "nvram"))->bytes;
    // The configuration's records in the store it holds (non-volatile: a
    // load replaces them)
    tnt_nvram_seed(gc->nvram, params);
    // The shared mac-io core: one bank, DBDMA channels 0-10 its sources 0-10
    macio_t *m = &gc->mio;
    macio_init(m, "Grand Central", 1, cfg->ppc, DBDMA_CHANNELS_GRAND_CENTRAL, NULL);
    m->log = &log_gate_grand_central;
    m->src = (macio_sources_t){.via1 = TNT_INT_VIA1,
                               .scca = TNT_INT_SCCA,
                               .sccb = TNT_INT_SCCB,
                               .swim3 = TNT_INT_SWIM3,
                               .mesh = TNT_INT_MESH,
                               .nmi = TNT_INT_NMI};
    m->chan = (macio_channels_t){.swim3 = 1, .mesh = 10, .scca_tx = 4, .scca_rx = 5};
    m->dbdma = machine_built_child(cfg, self, "dma");
    m->floppy = machine_built_child(cfg, self, "floppy");
    m->fdc = machine_built_child(cfg, self, "fdc");
    gc->mace = machine_built_child(cfg, self, "ethernet");
    gc->gbus = machine_built_child(cfg, self, "gbus");
    tnt_eprom_fill(gc->eprom);
    gc->lcd = machine_built_child(cfg, self, "lcd");
    m->snd = machine_built_child(cfg, self, "sound");
    gc->scsi96 = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 0)));
    if (gc->desc->kind == TNT_BOARD_MAC)
        m->mesh = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 1)));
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
    // The shared core wires the DBDMA engine, the SWIM3, the AWACS cell and
    // MESH where there is one (macio_connect).
    macio_connect(&gc->mio, cfg);
    tnt_scsi0_port_init(gc); // DBDMA ch-0 port (53C94 pdma)
    if (gc->mace)
        tnt_mace_connect(gc);
    if (gc->gbus) {
        gc->gbus->gc = gc;
        gc->gbus->lcd = gc->lcd;
    }
}

// Its config presence goes off Bandit 1's bus before the block that holds it
// is freed: the bridge is Grand Central's parent, destroyed after it, and its
// bus would otherwise still name a device in freed memory.
static void gc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    tnt_gc_t *gc = state;
    if (gc->dev.bus)
        pci_bus_remove_device(gc->dev.bus, &gc->dev);
    free(gc);
}

static const object_build_ops_t gc_build = {.children = gc_build_children,
                                            .construct = gc_build_construct,
                                            .connect = gc_build_connect,
                                            .destroy = gc_build_destroy};
