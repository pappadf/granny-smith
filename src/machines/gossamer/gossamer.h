// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer.h
// The Gossamer family (the beige Power Macintosh G3: desktop, mini tower,
// Server G3) — the third PowerPC machine family.  Where TNT was
// Hammerhead + Bandit + Grand Central, Gossamer is one merchant chip and
// one Apple chip on a single 33 MHz PCI bus:
//
//   * Grackle (Motorola MPC106): memory controller AND PCI host bridge in
//     one part, every register of it in PCI configuration space of device
//     0, reached through CONFIG_ADDR/CONFIG_DATA at $FEC00000/$FEE00000
//     (grackle.c);
//   * Heathrow (343S1201): Grand Central's register layout grown a second
//     interrupt bank, a Feature Control Register, two ATA cells and BMAC,
//     sitting on the PCI bus as device $10 with a 512 KB BAR the boot
//     program itself assigns to $F3000000 (heathrow.c).
//
// Around those: the PowerPC 750 (the ppc core's CPU_MODEL_PPC750), the
// board-identification halfword at $FF000004, Cuda (fourth instance of
// core/peripherals/cuda.c) whose I2C bus carries the three DIMMs' SPD EEPROMs and the
// PERCH personality-card ID EEPROM (gossamer_i2c.c), and the cells the
// repository already models (6522, Z8530, MESH, SWIM3, DBDMA).
//
// On this platform hardware bring-up is guest code twice over: the boot
// program in the ROM's ExceptionTable programs Grackle and Heathrow, sizes
// RAM from the SPD bytes it reads over Cuda I2C and computes the clocks
// from the board register and HID1; then Open Firmware 2.4 (2.0f1 on the
// first ROM) probes the bus and builds the device tree.  The emulator
// implements the registers they touch and nothing they compute.
//
// Register truth: Motorola, "MPC106 PCI Bridge/Memory Controller User's
// Manual", MPC106UM/AD Rev 1 (1997); Apple, "Power Macintosh G3 Computers"
// Developer Note (1998); IBM/Motorola, "MPC750 RISC Microprocessor User's
// Manual" (MPC750UM/D); the shipping Gossamer ROMs (their boot program,
// NanoKernel and Open Firmware); and the OS driver corpus for this
// machine.  Per-register citations in the .c files.

#ifndef GS_MACHINES_GOSSAMER_H
#define GS_MACHINES_GOSSAMER_H

#include "ata.h" // the two ATA cells
#include "board_io.h" // board_io_t, the island decode engine
#include "checkpoint.h"
#include "davbus.h" // the DAVbus sound cell (Screamer face)
#include "escc_dbdma.h"
#include "image_class.h"
#include "machine.h"
#include "machine_profile.h"
#include "memory.h"
#include "pci.h"
#include "ppc_build.h"
#include "swim3.h"
#include "swim3_dbdma.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct cuda; // the shared behavioral Cuda model (core/peripherals/cuda.h)
struct dbdma; // the DBDMA engine (core/peripherals/dbdma.h)
struct object;

// === Endianness =============================================================
// The TNT rule, unchanged: a big-endian memory map with every register
// block that is little-endian on the chip (Grackle's configuration
// registers, the Heathrow control block, DBDMA registers and descriptors)
// swapped at its edge.  This is the one sanctioned swap point in the
// family.
#define GOS_LE32(x) __builtin_bswap32((uint32_t)(x))

// === Physical map (Grackle address map B, MPC106UM Table 3-4) ===============
#define GOS_PCI_MEM_BASE  0x80000000u // PCI memory, passed through 1:1
#define GOS_PCI_MEM_SIZE  0x7D000000u // ...up to $FCFFFFFF
#define GOS_PCI_ISA_MEM   0xFD000000u // PCI memory 0-16 MB (top byte cleared)
#define GOS_PCI_IO_BASE   0xFE000000u // PCI I/O 0-8 MB
#define GOS_PCI_IO_SIZE   0x00800000u
#define GOS_CFG_ADDR_BASE 0xFEC00000u // CONFIG_ADDR, every word aliased (2 MB)
#define GOS_CFG_ADDR_SIZE 0x00200000u
#define GOS_CFG_DATA_BASE 0xFEE00000u // CONFIG_DATA, every word aliased (1 MB)
#define GOS_CFG_DATA_SIZE 0x00100000u
#define GOS_INTACK_BASE   0xFEF00000u // PCI interrupt acknowledge (1 MB, nothing answers)
#define GOS_BOARD_BASE    0xFF000000u // ROM bank 1: the board-register page (8 MB)
#define GOS_BOARD_SIZE    0x00800000u
#define GOS_ROM_BANK0     0xFF800000u // ROM bank 0 (8 MB; the 4 MB image aliases through it)
#define GOS_ROM_BASE      0xFFC00000u // the 4 MB ROM; reset vector $FFF00100
#define GOS_HEATHROW_SIZE 0x00080000u // Heathrow BAR0: 512 KB

// PCI device numbers on the one Grackle bus (the ROM's probe list and the
// device tree; the ROM's device -> source literal pairs $C/$1C $D/$17 $E/$18
// $F/$19 $12/$16).
#define GOS_DEV_GRACKLE  0x00 // the bridge itself (no IDSEL)
#define GOS_DEV_PERCH    0x0C // the personality-card slot's PCI presence
#define GOS_DEV_SLOT_A1  0x0D
#define GOS_DEV_SLOT_B1  0x0E
#define GOS_DEV_SLOT_C1  0x0F
#define GOS_DEV_HEATHROW 0x10 // mac-io@10
#define GOS_DEV_ATI      0x12 // the on-board Rage, "slot" F1

#define GOS_PCI_BUS 0 // the family's only bus index (pci_slot_decl_t.bus)

// === Heathrow interrupt sources (bank 1 = 0-31, bank 2 = 32-63) ============
// Source n is bit (n & 31) of bank (n >> 5), little-endian bit numbering —
// the numbers every AAPL,interrupts property in the Rev C device tree uses.
// DBDMA completions are held levels on their own sources, and on Heathrow
// the channel index is NOT the source: see gos_dbdma_source().
#define GOS_INT_MESH    12 // $0C
#define GOS_INT_ATA0    13 // $0D
#define GOS_INT_ATA1    14 // $0E
#define GOS_INT_SCCA    15 // $0F
#define GOS_INT_SCCB    16 // $10
#define GOS_INT_DAVBUS  17 // $11 Screamer
#define GOS_INT_VIA     18 // $12 VIA / Cuda
#define GOS_INT_SWIM3   19 // $13
#define GOS_INT_NMI     20 // $14 programmer's switch
#define GOS_INT_PERCH2  21 // $15
#define GOS_INT_ATI     22 // $16 on-board graphics (device $12)
#define GOS_INT_SLOT_A1 23 // $17
#define GOS_INT_SLOT_B1 24 // $18
#define GOS_INT_SLOT_C1 25 // $19
#define GOS_INT_PERCH1  26 // $1A
#define GOS_INT_PERCH   28 // $1C the PERCH slot as PCI device $0C
#define GOS_INT_BMAC    42 // $2A (bank 2)
#define GOS_INT_SOURCES 64

// Heathrow's thirteen DBDMA channel blocks (the mac-io children's `reg`
// properties in the Rev C device tree).
#define GOS_DMA_MESH    0
#define GOS_DMA_SWIM3   1
#define GOS_DMA_BMAC_TX 2
#define GOS_DMA_BMAC_RX 3
#define GOS_DMA_SCCA_TX 4
#define GOS_DMA_SCCA_RX 5
#define GOS_DMA_SCCB_TX 6
#define GOS_DMA_SCCB_RX 7
#define GOS_DMA_AUD_OUT 8
#define GOS_DMA_AUD_IN  9
#define GOS_DMA_ATA0    11
#define GOS_DMA_ATA1    12

// === Per-model board descriptor =============================================
typedef struct gossamer_board_desc {
    // The board-identification halfword at $FF000004, which the boot
    // program decodes: bit 15 = SWIM3 floppy (clear = PC MFDC),
    // bit 14 clear = burst-capable ROM, bits 13-8 = PCI PRSNT# pairs (all
    // ones when the slots are empty), bits 7-5 = processor-module ID (the
    // index into the boot program's L2CR table), bit 4 = 1 unless an
    // All-in-One personality card is fitted, bits 3-1 = bus-clock code
    // (6 = 66.82 MHz), bit 0 = 1 unless a Bose module is fitted.
    uint16_t board_id;
    uint32_t bus_hz; // 60x bus clock (66,820,000 on every shipping board)
    // The 750's identity: PVR and HID1 (PLL_CFG[0-3] in bits 31-28 — the
    // index into the boot program's CPU-clock table; code 10 = 4x, 7 = 4.5x,
    // 11 = 5x on the 66.82 MHz bus).
    uint32_t pvr;
    uint32_t hid1;
    // The on-board ATI (device $12): PCI device id and revision.
    uint16_t ati_device;
    uint8_t ati_revision;
    // The PERCH card's ID EEPROM (I2C $53), 16 significant bytes; NULL =
    // no card fitted.
    const uint8_t *perch_eeprom;
} gossamer_board_desc_t;

// === Grackle state (grackle.c) ==============================================
// The 256-byte little-endian configuration space of device 0, held as the
// bytes a config read returns (byte i = config offset i), plus the
// CONFIG_ADDR latch and the DIMM inventory the memory controller decodes.
#define GOS_GRACKLE_CFG 256
#define GOS_DIMMS       3 // three 168-pin SDRAM DIMM slots
#define GOS_MEM_BANKS   8 // Grackle's eight chip-select banks

// machine.board.grackle (grackle.c): its block is the register file, the
// CONFIG_ADDR latch and its device-0 header's configuration bytes.
typedef struct gos_grackle {
    uint8_t cfg[GOS_GRACKLE_CFG];
    uint32_t cfg_addr; // CONFIG_ADDR latch (little-endian value)
    // Host RAM behind each Grackle bank (0 = no DIMM side there) and
    // where in host RAM its storage starts.  Carved from the profile's RAM
    // size at init; the ROM programs the bank registers from the matching
    // SPD bytes, and the decode follows the registers (grackle.c).
    uint32_t bank_size[GOS_MEM_BANKS];
    uint32_t bank_host_off[GOS_MEM_BANKS];
    pci_device_t dev; // Grackle's own header at device 0
    pci_bus_t *bus; // the PCI bus it bridges to (its slots' cards on it)

    // --- As built ----------------------------------------------------------
    memory_map_t *map; // the DRAM it decodes
    struct ppc *cpu; // the processor on its 60x bus (log annotations)
    memory_interface_t cfg_addr_if; // $FEC00000
    memory_interface_t cfg_data_if; // $FEE00000
    memory_interface_t intack_if; // $FEF00000
} gos_grackle_t;

// One DIMM: its SPD EEPROM (machine.board.grackle.heathrow.cuda.i2c.spd[k],
// whose block is the bytes) and the geometry gossamer_i2c.c builds them
// from.
#define GOS_SPD_SIZE 256
typedef struct gos_dimm {
    uint8_t spd[GOS_SPD_SIZE]; // first: the node's block (7-bit $50-$52)
    uint32_t side_bytes; // bytes per side (0 = slot empty)
    uint8_t sides; // 1 or 2 module banks
    uint8_t rows, cols; // address bits
} gos_dimm_t;

// === Heathrow state (heathrow.c) ============================================
#define GOS_NVRAM_SIZE 0x2000u // 8 KB, byte n at +$60000 + 16n

// machine.board.grackle.heathrow: its block is the registers up to `nvram`
// and its PCI header's configuration bytes.
typedef struct gos_heathrow {
    // Interrupt controller, two banks (index 0 = sources 0-31 at +$20..
    // +$2C, index 1 = sources 32-63 at +$10..+$1C).  Per bank: Events
    // edge-latches source rising edges, Levels is the live picture, and
    // the output latch / clear mode are Grand Central's (tnt.h), because
    // the Gossamer NanoKernel's kind-7 handler acknowledges each bank
    // with a $80000000 Clear write and classifies from Levels & Mask —
    // the TNT scheme, twice.
    uint32_t events[2];
    uint32_t mask[2];
    uint32_t levels[2];
    uint32_t latch[2];
    uint8_t mode1[2];
    uint8_t brightness, contrast; // +$32 / +$33 (All-in-One display)
    uint16_t reg30; // +$30..+$31 (no known user)
    uint32_t mbcr; // +$34 media-bay control / ID register
    uint32_t fcr; // +$38 Feature Control Register
    uint32_t aux; // +$3C aux control register
    // The 8 KB store behind +$60000: its nvram child's (heathrow.nvram), a
    // block of its own.
    uint8_t *nvram;
    pci_device_t dev; // Heathrow's header at device $10

    // --- As built: outside the block ---------------------------------------
    struct ppc *cpu; // whose external interrupt it drives
    memory_map_t *map; // the RAM its DMA masters reach
    // Its cells (typed pointers to its children): the PowerPC core's
    // low-speed chips the root moves under it, the DBDMA engine, the
    // SuperDrive and its SWIM3 with its channel-1 port, the MESH bus, the
    // Screamer cell, the ATA cells, the BMAC, and the I2C bus behind Cuda.
    ppc_core_t core;
    struct dbdma *dbdma;
    struct floppy *floppy;
    struct gos_fdc *fdc;
    struct scsi *scsi;
    struct mesh *mesh;
    struct gos_screamer *screamer;
    struct gos_ata *ata;
    struct bmac *bmac;
    // The BMAC's cable (gossamer_bmac.c): the network it is plugged into,
    // and the last frame it put on the wire (`last_tx`, host-side)
    struct gos_bmac_cable {
        struct atalk_conn *atalk;
        uint8_t last_tx[1536];
        int last_tx_len;
    } bmac_cable;
    struct gos_i2c *i2c;
    escc_dbdma_t escc_dma; // the ESCC's four DBDMA ports (runtime/escc_dbdma.c; wired in connect)
    // Its byte decode: the range table bound to its VIA and SCC.  Host
    // pointers, never checkpointed.
    board_io_t io;
    memory_interface_t interface; // BAR0 backing
} gos_heathrow_t;

// === I2C devices behind Cuda (gossamer_i2c.c) ===============================
#define GOS_PERCH_SIZE 256
// i2c.personality_id: the PERCH card's ID EEPROM (7-bit $53).
typedef struct gos_perch {
    uint8_t rom[GOS_PERCH_SIZE];
    bool present;
} gos_perch_t;
// i2c.audio_processor: the TDA7433's registers (8-bit $8A), see
// gos_tda7433_gains.
typedef struct gos_tda7433 {
    uint8_t reg[8];
} gos_tda7433_t;
// machine.board.grackle.heathrow.cuda.i2c: the bus's byte pointer (its
// block) and the devices on it (its children).
typedef struct gos_i2c {
    // Each EEPROM's own address counter (the DIMMs' SPDs, then the PERCH
    // ID): set by a subaddress, advanced by every byte read.
    uint8_t ptr[GOS_DIMMS + 1];
    gos_dimm_t *dimm[GOS_DIMMS];
    gos_perch_t *perch;
    gos_tda7433_t *tda7433;
} gos_i2c_t;
// The bus as the build engine makes it (machine_build.h), with its devices.
extern const struct object_build_ops gos_i2c_build_ops; // an i2c_bus_class object

// === The cells behind Heathrow ===============================================

// machine.board.grackle.heathrow.sound: the DAVbus sound cell at +$14000,
// Screamer variant, output on DBDMA channel 8: the register block is the
// node's block, the host is wiring.
typedef struct gos_screamer {
    davbus_host_t host; // first: its events' source is the cell's object
    davbus_t regs;
} gos_screamer_t;

// machine.board.grackle.heathrow.floppy.fdc: the shared SWIM3 model and its
// DBDMA channel-1 port (runtime/swim3_dbdma.c; the ring is checkpointed, the
// wiring is not).
typedef struct gos_fdc {
    swim3_t chip;
    swim3_dbdma_t port;
} gos_fdc_t;

// Callback context of one ATA cell (IRQ, DMA kick, the dma_pump event's
// source): names its ATA object and its cell.
struct gos_ata;
typedef struct gos_ata_ctx {
    struct gos_ata *ata;
    sched_event_t ev_dma_pump; // its event types (scheduler handles)
    int cell;
} gos_ata_ctx_t;

// machine.board.grackle.heathrow.ata: the two ATA cells (+$20000, +$21000)
// and the SCSI bus that carries their ATAPI CD-ROMs (its child `atapi`):
// gossamer_ata.c.  Its block is the ATAPI bus and both channels.
typedef struct gos_ata {
    struct config *cfg; // the machine whose media its bays hold
    ata_channel_t ata[2];
    gos_ata_ctx_t ata_ctx[2];
    struct scsi *atapi;
    gos_heathrow_t *hr; // where its interrupts land: wired in connect
    struct dbdma *dbdma; // Heathrow's DBDMA engine (channels 11 and 12): wired in connect
    const uint32_t *fcr; // Heathrow's Feature Control Register: wired in connect
    struct object *ata_channels_object; // ata.channel
    struct object *ata_channel_objects[2]; // ata.channel[c]
    struct object *ata_channel_devices_objects[2]; // ata.channel[c].device
    struct object *ata_device_objects[4]; // ata.channel[c].device[d], by U = c * 2 + d
    image_node_t ata_nodes[4]; // both nodes' data: the config and U (image_class.h)
} gos_ata_t;
// The cells as the build engine makes them (machine_build.h).
extern const class_desc_t gos_ata_class;

// === The board ==============================================================

// machine.board: the $FF000000 board-register page (the board-ID halfword),
// the ROM windows, and typed pointers to its chips.
typedef struct gos_board {
    const gossamer_board_desc_t *desc;
    config_t *cfg; // the machine the board is (its frame tick's way back)
    gos_grackle_t *grackle; // machine.board.grackle
    gos_heathrow_t *hr; // machine.board.grackle.heathrow
    memory_interface_t board_if; // $FF000000 bank-1 page
} gos_board_t;

static inline const gossamer_board_desc_t *gos_board(config_t *cfg) {
    return (const gossamer_board_desc_t *)cfg->machine->board;
}

// The board, for what is handed the machine (the island's rows): the machine's
// `board` child.
gos_board_t *gos_board_of(config_t *cfg);

// === gossamer.c =============================================================

extern const struct object_build_ops gossamer_family;

// The configuration's records in Heathrow's NVRAM, written by its construct
// over the factory store `nv` (config_seed.h).
struct machine_build_params;
void gos_nvram_seed(uint8_t *nv, const struct machine_build_params *p);
extern const storage_bus_decl_t gossamer_storage[];
extern const storage_device_decl_t gossamer_default_storage[];
extern const builtin_video_desc_t gossamer_builtin_video;
extern const pci_slot_decl_t gossamer_pci_slots[];
// The object that decodes the family's one PCI bus (hw_profile_t.pci_bus_places).
extern const char *const gossamer_pci_bus_places[];
// Shared by pmg3dt and pmg3mt (gossamer.c): the DIMM totals and the
// Whisper card's ID EEPROM.
extern const uint32_t gossamer_ram_options_kb[];
extern const uint8_t gossamer_whisper_eeprom[16];

// DBDMA channel -> Heathrow interrupt source (the table, not the index:
// ATA 11/12 on sources 2/3, BMAC 2/3 on bank-2 sources 32/33).  -1 for a
// channel with no interrupt (10).
int gos_dbdma_source(int chan);

// === grackle.c ==============================================================

// Grackle as the build engine makes it (machine_build.h): machine.board.grackle,
// with Heathrow and its slots as its children.  Its construct builds the
// bridge: config ports, the PCI bus, Grackle's own header at device 0, the
// PCI memory/I/O windows and the bank inventory from the DIMMs, with the
// cards of its slots on its bus; its connect seats Heathrow there.
extern const class_desc_t gos_grackle_class;
void gos_grackle_reset(gos_grackle_t *g); // power-on register file (DIMM inventory survives)

// === heathrow.c =============================================================

// Heathrow as the build engine makes it (machine_build.h), with its NVRAM and
// its cells.
extern const class_desc_t gos_heathrow_class;
void gos_heathrow_reset(gos_heathrow_t *hr); // power-on registers (NVRAM survives)
// Seat its header and BAR0 backing at device $10 on Grackle's bus (Grackle's
// connect).
void gos_heathrow_pci_attach(gos_heathrow_t *hr, struct pci_bus *bus);
// Hand Heathrow the PowerPC core's low-speed cells the root moved under it:
// its VIA and SCC island rows, the ESCC's DBDMA ports (the root's connect).
void gos_heathrow_take_core(gos_heathrow_t *hr, const ppc_core_t *core, const char *model);
// Level of interrupt source n (0-63): updates Levels, edge-latches into
// Events, recomputes the CPU line.
void gos_set_source(gos_heathrow_t *hr, int n, bool level);
void gos_recompute_irq(gos_heathrow_t *hr);
// The receivers of VIA1's and the SCC's interrupt lines (their context
// Heathrow).
void gos_heathrow_via1_irq(void *hr, bool active);
void gos_heathrow_scc_irq(void *hr, bool active);

// === gossamer_i2c.c =========================================================

// The Cuda I2C transaction hooks (cuda_connect_i2c), on the bus (a
// gos_i2c_t).
int gos_i2c_read(void *ctx, uint8_t addr8, bool has_sub, uint8_t sub, uint8_t *out, int max);
bool gos_i2c_write(void *ctx, uint8_t addr8, const uint8_t *data, int len);
// The TDA7433's volume and front attenuators as the stage after the codec
// (davbus_host_t.post_gains, on a gos_tda7433_t): applied to the codec's
// output gains and mute.
void gos_tda7433_gains(void *ctx, uint32_t *gl_x65536, uint32_t *gr_x65536, bool *mute);

// === gossamer_ata.c =========================================================

#define GOS_HR_ATA0    0x20000u // cell 0; cell 1 follows at +$1000
#define GOS_HR_ATA_END 0x22000u

// gossamer_bmac.c — the Ethernet cell, as the build engine makes it
// (machine.board.grackle.heathrow.ethernet; its block is the cell's).
struct bmac;
extern const class_desc_t gos_bmac_class;
// Its IRQ into Heathrow and DBDMA ports 2/3 (Heathrow's connect).
void gos_bmac_connect(gos_heathrow_t *hr);
void gos_bmac_fcr_changed(struct bmac *b, uint32_t old, uint32_t fcr);
uint8_t gos_bmac_read8(struct bmac *b, uint32_t off);
void gos_bmac_write8(struct bmac *b, uint32_t off, uint8_t value);
uint16_t gos_bmac_read16(struct bmac *b, uint32_t off);
void gos_bmac_write16(struct bmac *b, uint32_t off, uint16_t value);
uint32_t gos_bmac_read32(struct bmac *b, uint32_t off);
// The BMAC cycles as inspections (memory_interface_t.peek_*): no read-to-clear.
uint8_t gos_bmac_peek8(struct bmac *b, uint32_t off);
uint16_t gos_bmac_peek16(struct bmac *b, uint32_t off);
uint32_t gos_bmac_peek32(struct bmac *b, uint32_t off);
void gos_bmac_write32(struct bmac *b, uint32_t off, uint32_t value);

// The cells' DBDMA ports, Heathrow's interrupts and its FCR, then the cells
// follow it (Heathrow's connect).
void gos_ata_connect(gos_heathrow_t *hr);
void gos_ata_reset(gos_ata_t *a);
void gos_ata_fcr_changed(gos_ata_t *a, uint32_t old, uint32_t fcr);
uint8_t gos_ata_read8(gos_ata_t *a, uint32_t off);
void gos_ata_write8(gos_ata_t *a, uint32_t off, uint8_t value);
uint16_t gos_ata_read16(gos_ata_t *a, uint32_t off);
void gos_ata_write16(gos_ata_t *a, uint32_t off, uint16_t value);
uint32_t gos_ata_read32(gos_ata_t *a, uint32_t off);
void gos_ata_write32(gos_ata_t *a, uint32_t off, uint32_t value);
// The same reads without their side effects (an inspection; see ata_peek).
uint8_t gos_ata_peek8(gos_ata_t *a, uint32_t off);
uint16_t gos_ata_peek16(gos_ata_t *a, uint32_t off);
uint32_t gos_ata_peek32(gos_ata_t *a, uint32_t off);

// What both G3 profiles (pmg3dt, pmg3mt) carry identically: the 750 on
// the architected split-BAT MMU (MPC750UM §5), a 32-bit bus, 64 MB of the
// three DIMM slots' 768 MB, the 4 MB ROM ($78F57389 / $79D68D63), the
// board's storage, slots and built-in video, LocalTalk, one SuperDrive.
// A model file includes of_nvram.h and slot_tables.h for the names.
#define GOSSAMER_PROFILE_COMMON                                                                                        \
    .cpu_model = CPU_MODEL_PPC750, .mmu_kind = MMU_PPC_604, .address_bits = 32, .ram_default = 0x4000000,              \
    .ram_max = 0x30000000, .rom_size = 0x400000, .ram_options = gossamer_ram_options_kb, .storage = gossamer_storage,  \
    .default_storage = gossamer_default_storage, .appletalk = true, .builtin_video = &gossamer_builtin_video,          \
    .cdrom_drive = &scsi_cd_drive_applecd_sc_plus, .floppy_slots = mac_floppy_slots_1hd,                               \
    .floppy_path = "machine.board.grackle.heathrow.floppy", .pci_slots = gossamer_pci_slots,                           \
    .pci_bus_places = gossamer_pci_bus_places, .family = &gossamer_family, .of_nvram_check = of_nvram_check_g3

#endif // GS_MACHINES_GOSSAMER_H
