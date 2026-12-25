// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// tnt.h
// The TNT family (Power Macintosh 7500/8500/9500) — the second PowerPC
// machine family, and the repository's first PCI platform.  Where PDM was
// "AMIC plus bespoke DMA per device", TNT is one DMA architecture (DBDMA)
// behind one I/O controller (Grand Central), reached through a PCI host
// bridge (Bandit), under a north bridge (Hammerhead).
//
// Board model: Hammerhead (343S1142: system bus / DRAM / ROM / L2
// controller) + one or two Bandits (343S1126: AR-to-PCI bridge) + Chaos
// (343S1155: the display-bus variant) + Grand Central (343S1125:
// interrupt controller, eleven DBDMA engines, and the apertures for every
// legacy I/O cell) around silicon the repo already models (Cuda, 6522,
// 53C96, Z8530).  On this platform even hardware bring-up is guest code:
// the ROM's own Open Firmware 1.0.5 probes the chipset, sizes memory and
// builds the device tree — the emulator implements only the registers it
// touches.
//
// Register truth: the shipping 4 MB TNT ROM (its Open Firmware device
// tree, 68k DecoderInfo tables and ConfigInfo page), Apple, "Power
// Macintosh 7500 and 8500 Computers" Developer Note (1995), Apple, "Power
// Macintosh 9500 Computer" Developer Note (1995), and the OS driver
// corpus for these exact machines (Linux powermac, NetBSD macppc,
// OSF/Apple MkLinux DR3).  Per-register citations in the .c files.
//
// The family: the machine skeleton (memory map, Hammerhead, Bandit
// config space, Grand Central decode + interrupt block, BoxID, banked
// NVRAM, Cuda/VIA) and the DBDMA engine (dbdma.c) behind the island's
// +$8000 channel window, which MESH, AWACS, the floppy and the other
// datapaths run through.

#ifndef GS_MACHINES_TNT_H
#define GS_MACHINES_TNT_H

#include "awacs.h" // shared ASCO codec semantics (core/peripherals/)
#include "board_io.h" // board_io_t, the island decode engine
#include "checkpoint.h"
#include "davbus.h" // the DAVbus sound cell (core/peripherals/)
#include "display.h"
#include "display_class.h" // scanout descriptor (control.c presents through it)
#include "display_ramdac.h" // the RaDACal palette ports
#include "gbus.h" // the ANS GBUS island: board registers, keyswitch, LCD
#include "machine.h"
#include "machine_profile.h"
#include "memory.h"
#include "pci.h" // the generic PCI core: bus, device, config header
#include "ppc_build.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

#include "escc_dbdma.h"
#include "swim3.h"
#include "swim3_dbdma.h"

struct cuda; // the shared behavioral Cuda model (core/peripherals/cuda.h)
struct dbdma; // the DBDMA engine (dbdma.h)
struct scsi_53c96; // the external-bus SCSI chip (core scsi_53c96.h)

// === Endianness =============================================================
// The one structural rule of this platform: Grand Central, the Bandit/Chaos
// config ports, DBDMA (registers AND in-memory descriptors), Control and
// AWACS are little-endian devices behind a big-endian bus with NO byte-lane
// swapper — software swaps (the guest uses lwbrx/stwbrx).  The memory map
// stays big-endian; each LE register block applies TNT_LE32 at its edge,
// so a guest lwbrx of a register yields the little-endian value the model
// stores.  This macro is the ONLY sanctioned swap point in the family.
#define TNT_LE32(x) __builtin_bswap32((uint32_t)(x))

// === Physical map ===========================================================
// Chaos bridge + its device space, Bandit 1 (config ports + its 8 MB PCI
// I/O window at the same base), the Grand Central island, Bandit 2
// (9500/9600 and the Network Servers), Hammerhead, ROM.
//
// The two 16 MB windows above each Bandit are NOT interchangeable, and a
// real 9500's own `ranges` property (Apple TN1062) says which is which:
//
//     01000000 00000000 00000000  F2000000  00000000 00800000   I/O,  8 MB
//     02000000 00000000 F3000000  F3000000  00000000 01000000   mem, 16 MB
//
// so the bridge base carries PCI I/O and the next 16 MB is pass-through
// MEMORY — which is how Grand Central is reached.  (This comment used to
// call $F3000000 "the base of Bandit 1 PCI I/O"; it is the opposite.)
#define TNT_CHAOS_BASE     0xF0000000u // Chaos bridge (config ports)
#define TNT_BANDIT1_BASE   0xF2000000u // Bandit 1 bridge: config ports + PCI I/O
#define TNT_GC_BASE        0xF3000000u // Grand Central: Bandit 1 pass-through memory
#define TNT_GC_ISLAND_SIZE 0x00020000u // the 128 KB Grand Central decodes at that base
#define TNT_BANDIT2_BASE   0xF4000000u // Bandit 2 bridge (9500/9600, ANS): ports + PCI I/O
#define TNT_HH_BASE        0xF8000000u // Hammerhead register window (2 KB)
#define TNT_ROM_BASE       0xFFC00000u // 4 MB ROM; reset vector $FFF00100
#define TNT_PCI_MEM1       0x80000000u // Bandit 1 PCI memory space (256 MB)
#define TNT_PCI_MEM_VCI    0x90000000u // Chaos/VCI PCI memory space (256 MB)
// A Bandit's PCI I/O window: 8 MB at the bridge base, of which only the
// low 16 address bits are driven, so the 64 KB I/O space aliases through
// it 128 times (TN1062's `ranges`, above).
#define TNT_PCI_IO_SIZE 0x00800000u

// Config-port offsets from a bridge base (identical on Bandit and Chaos).
#define TNT_PCI_CFG_ADDR 0x800000u // config address port (4 bytes, LE)
#define TNT_PCI_CFG_DATA 0xC00000u // config data port (8 bytes decoded)

// Family bus numbering — what a pci_slot_decl_t's `.bus` field names.
#define TNT_PCI_BUS_1   0 // Bandit 1 (all machines)
#define TNT_PCI_BUS_2   1 // Bandit 2 (9500/9600 and the Network Servers)
#define TNT_PCI_BUS_VCI 2 // Chaos, the display bus

// === Grand Central external-interrupt map, Network Server personality =======
// Apple, "Network Server Hardware Developer Notes", 1996, §4.2, p. 16: the
// ANS "keeps the critical positions of PowerMac 9500; however, F/W SCSI
// interrupts are moved to Bandit's positions."  Exactly three lines differ
// from the Macintosh boards — EXT1 (was Reserved) takes BOTH Bandits'
// ganged bus-timeout error line, and EXT2/EXT6 (were Ban1_Int/Ban2_Int)
// take the two fast/wide 53C825A controllers.  The internal Grand Central
// assignments (TNT_INT_SCSI0/MACE/SCCA/SCCB/AWACS/VIA1/SWIM3) are
// explicitly unchanged; TNT_INT_MESH simply goes unused.
//
// NOTE the trap: a slot's line does NOT follow its bridge.  Slot 3
// sits on Bandit 2 but keeps EXT5 — the line a 9500 gives Bandit 1's third
// slot — so the map is DATA in the profile's slot table, never derived.
#define ANS_INT_ERROR    21 // EXT1: Error_Int, both Bandits ganged
#define ANS_INT_FW0      22 // EXT2: FW0_Int — 53C825A #0 (IDSEL 17)
#define ANS_INT_SLOT1    23 // EXT3
#define ANS_INT_SLOT2    24 // EXT4
#define ANS_INT_SLOT3    25 // EXT5 (on Bandit 2 — see above)
#define ANS_INT_FW1      26 // EXT6: FW1_Int — 53C825A #1 (IDSEL 18)
#define ANS_INT_SLOT4    27 // EXT7
#define ANS_INT_SLOT5    28 // EXT8
#define ANS_INT_SLOT6    29 // EXT9
#define ANS_INT_SECTOPRI 30 // EXT10: the MP doorbell (GBUS $19000 access)

// Which board personality a profile describes.  The ANS is a fourth board
// on this family, not a new one: same Hammerhead, same two Bandits, same
// Grand Central and its entire internal subtree, same 60x bus, same DBDMA
// (Apple, ibid., §1: "much of the hardware detail which is fully documented
// in the PowerMac family is not repeated here").  What differs is the
// sixteen-item delta this enum selects.
typedef enum tnt_board_kind {
    TNT_BOARD_MAC = 0, // Power Macintosh 7500/8500/9500
    TNT_BOARD_SHINER, // Apple Network Server 500/700 ("Shiner")
} tnt_board_kind_t;

// === The on-board RAMDAC behind Grand Central +$1B000 =======================
// Control's RaDACal on the Hammerhead boards, Platinum's DACula on the
// Catalyst board (7200): the byte cells Grand Central decodes and hands to
// whichever video chip the board has (the board's connect).  `peek` is the
// read without its RGB-phase step.
typedef struct tnt_dac_ops {
    uint8_t (*read)(void *chip, uint32_t offset);
    uint8_t (*peek)(void *chip, uint32_t offset);
    void (*write)(void *chip, uint32_t offset, uint8_t value);
} tnt_dac_ops_t;
extern const tnt_dac_ops_t tnt_control_dac;
extern const tnt_dac_ops_t tnt_platinum_dac;

// === Per-model board descriptor =============================================
typedef struct tnt_board_desc {
    // BoxID power-on value (little-endian bit numbering — the guest reads
    // the register with lwbrx).  Bit 8 is the factory-test strap (must be
    // clear); bit 14 = MESH present; bit 15 idles pulled high; LE bit 11
    // = 8500 (the 68k identification's second discriminator — decoded
    // from the shipping ROM at $FFC14844, see grand_central.c).
    uint32_t boxid;
    // Hammerhead identity: the part identifier at +$00 (first byte $39
    // selects the TNT identification path; $3001xxxx is the 7200), and
    // the +$20 register whose bit 30 ($40000000) marks the 9500.
    uint32_t hh_id;
    uint32_t hh_r20;
    uint32_t bus_hz; // processor (AR) bus clock: 50/40/44 MHz
    int bandit_count; // 1 (7200/7300/7500/7600/8500/8600) or 2 (9500/9600, ANS)

    // === The Network Server delta (Apple, ibid., §1.1 table) ================
    tnt_board_kind_t kind; // MAC (default) or SHINER
    // MESH, the internal fast-SCSI cell.  Delta #4: the ANS has no MESH at
    // all — two 53C825A PCI controllers replace it — so the cell must not be
    // constructed, must not decode island +$18000, and must not appear in
    // the device tree.  A board flag rather than a #ifdef, because one
    // binary serves both boards.
    bool has_mesh;
    // The GBUS island (delta #6/#9/#13/#14): Grand Central's Generic Bus
    // chip selects, idle on a Macintosh, carrying the server's front-panel
    // LCD, board registers, keyswitch, Ethernet PROM and NVRAM ports here.
    bool has_gbus;
    // Parity DRAM (delta #7).  Counterintuitively the FASTER configuration:
    // "If parity is detected, 60 ns timing is set.  If parity is not
    // detected, 70 ns timing is set" (ibid., §5).
    bool has_parity;
    // L2 cache DIMM size in KB; 0 = no cache DIMM.  The ANS's DIMM is
    // "fit, form and function compatible with the PowerMac 8500 cache slot"
    // — 512 KB on the 500, 1 MB on the 700 (ibid., §6).  Reported through
    // Hammerhead +$E0.
    uint32_t l2_kb;
    // TwoSuppliesH — Board Register 1 bit 15, the redundant-PSU report and
    // the one register-level difference between a 700 and a 500 (§5.6).

    // Chaos (343S1155), the display-bus bridge at $F0000000 that Control
    // sits behind; every board but the 7200's.
    bool has_chaos;

    // === The Catalyst delta (Power Macintosh 7200) ===========================
    // Platinum (343S1184) for the memory controller and the on-board video
    // (false: Hammerhead and Control): both in one part, its VRAM aperture at
    // $F1000000 and the DACula RAMDAC behind Grand Central +$1B000
    // (platinum.c).
    bool platinum;
    uint32_t vram_kb; // Platinum VRAM fitted: 1024 (soldered), 2048 or 4096
} tnt_board_desc_t;

// === The Macintosh boards' straps ===========================================
// BoxID, as software reads it (little-endian bit numbering -- the guest
// reads the register with lwbrx), one bit per fact:
//
//   * bit 15 idles pulled HIGH on every board but the 7300's, whose low
//     strap is what the System's identification patch reads (pm7300.c);
//   * bit 14 = MESH present;
//   * bit 13 SET = 7500: Open Firmware's model decode (OpenFW image $10592)
//     reads BoxID as xw@>>11 into its machine word and picks "AAPL,7500"
//     over "AAPL,8500" on it (an earlier "composite video" reading was
//     wrong);
//   * bit 11 SET = 8500, the 68k identification's one BoxID test (the
//     shipping ROM's routine at $FFC14844); the 9500 is told apart by
//     Hammerhead +$20 instead (below);
//   * bit 8 is the factory-test strap, idling HIGH.  POST reads it
//     ($FFF201FC, `lwbrx` + `andi. r6,r6,0x100`) on every boot whose NVRAM
//     already carries POST's "RobG" log signature -- every boot but the
//     first on a formatted store -- and CLEAR sends the machine into the
//     ROM's Serial Test Manager (`>` on ttya, no timeout) before Open
//     Firmware ever runs: no device tree, no BAR assignment, a black
//     screen (#115).  The earlier reading of the strap as "set = test
//     monitor" was made on ladder rows that always booted a virgin store,
//     where POST takes the fresh-log path and never tests the bit.  The
//     Network Server board (ans500.c) found the same law.
//
// The 1997 boards (7300/7600/8600/9600) "have the same machine ID values
// as their earlier counterparts" (Apple, "Power Macintosh 7300, 7600, 8600,
// and 9600 Computers" Developer Note, 1996, "Machine Identification"), so
// each takes its predecessor's straps from here.
#define TNT_BOXID_IDLE     0x8000u // bit 15: pulled high
#define TNT_BOXID_MESH     0x4000u // bit 14: MESH present
#define TNT_BOXID_OF_7500  0x2000u // bit 13: Open Firmware's 7500 pick
#define TNT_BOXID_68K_8500 0x0800u // bit 11: the 68k routine's 8500
#define TNT_BOXID_NO_TEST  0x0100u // bit 8: the factory-test strap, idling high
#define TNT_BOXID_7500     (TNT_BOXID_IDLE | TNT_BOXID_MESH | TNT_BOXID_OF_7500 | TNT_BOXID_NO_TEST)
#define TNT_BOXID_8500     (TNT_BOXID_IDLE | TNT_BOXID_MESH | TNT_BOXID_68K_8500 | TNT_BOXID_NO_TEST)
#define TNT_BOXID_9500     (TNT_BOXID_IDLE | TNT_BOXID_MESH | TNT_BOXID_NO_TEST)
// Hammerhead identity: the part identifier's first byte $39 selects the
// ROM's TNT path (a $3001xxxx identifier is the 7200/Catalyst, platinum.c).
// The +$20 register's top byte is Open Firmware's class selector
// (m = (b>>5) | ((b>>1)&8): $80 -> 4 -> 7500/8500, $40 -> 2 -> 9500), and
// its bit 30 is the 68k routine's 9500 test.  Without bit 31 a 7500/8500
// gets compatible "AAPL,????" and Open Firmware never instantiates the
// chaos/control display nodes (the boot never reaches video); set it on a
// 9500 and OF classifies the box as a 7500/8500.
#define TNT_HH_ID       0x39000000u
#define TNT_HH_R20_7500 0x80000000u // the 7500/8500 class
#define TNT_HH_R20_9500 0x40000000u // the 9500 class
// The fields every Hammerhead Macintosh board shares: the TNT identifier,
// MESH and the Chaos bridge.
#define TNT_MAC_BOARD_COMMON .hh_id = TNT_HH_ID, .kind = TNT_BOARD_MAC, .has_mesh = true, .has_chaos = true
// ...and every Network Server board (Shiner): the BoxID's constant top
// byte (BoxId0 = 1, BoxId1 = 0) with bit 8 idling high (ans500.c), the
// 9500 arm of Hammerhead's +$20 selector, two Bandits, no MESH (two
// 53C825As), no Chaos (no video bus), the GBUS island and parity DRAM.
#define ANS_BOARD_COMMON                                                                                               \
    .boxid = 0x0800u | TNT_BOXID_NO_TEST, .hh_id = TNT_HH_ID, .hh_r20 = TNT_HH_R20_9500, .bandit_count = 2,            \
    .kind = TNT_BOARD_SHINER, .has_mesh = false, .has_chaos = false, .has_gbus = true, .has_parity = true

// === Hammerhead state (hammerhead.c) ========================================
// 128 x 32-bit registers on $10 centres, big-endian (processor bus — the
// one non-LE block), store-and-readback with a handful of special offsets.
#define TNT_HH_REGS 128

#define TNT_HH_BANKS 26 // DRAM banks with a base-register pair each (+$1C0..+$4F0)
typedef struct tnt_hammerhead {
    uint32_t reg[TNT_HH_REGS]; // raw store; specials overlay on read
    // The DIMMs, as banks: bytes of DRAM behind each bank (0 = no DIMM
    // side there) and where in host RAM that bank's storage starts.
    // Carved from the profile's RAM size at init (hammerhead.c).
    uint32_t bank_size[TNT_HH_BANKS];
    uint32_t bank_host_off[TNT_HH_BANKS];

    // --- As built ----------------------------------------------------------
    const struct tnt_board_desc *desc; // its identity and L2 straps
    memory_map_t *map; // the DRAM it decodes
    struct ppc *cpu; // the processor on its bus (log annotations)
    memory_interface_t window; // $F8000000, its register file
} tnt_hammerhead_t;

// === The on-board RAMDAC's palette (tnt_fb.c) ===============================
// Control's RaDACal and Platinum's DACula are one design: a 256-entry CLUT
// behind an R/G/B-phased data port, and an eight-entry hardware-cursor
// palette behind a port of its own whose phase runs over the shared address
// register.  Byte-wide throughout (alignment 1), so embedding it where the
// three fields used to sit leaves both chips' checkpointed layouts as they
// were.
typedef struct tnt_dac_pal {
    uint8_t clut[256][3];
    uint8_t crsr[8][3];
    ramdac_seq_t crsr_seq;
} tnt_dac_pal_t;

// === An on-board video chip's scanout (tnt_fb.c) =============================
// What Control and Platinum each own beside their registers: their VRAM, the
// display descriptor derived from the registers, the views the renderer
// reads, and the machine.video node.  The descriptor is derived from the
// registers: a load of them marks it stale, and the next reader derives it.
typedef struct tnt_fb {
    uint8_t *vram; // TNT_VRAM_SIZE host buffer (bank 2 at +$200000)
    uint8_t *blank; // black stub presented while the raster is blanked
    uint8_t *compose; // hardware-cursor composite (derived, not checkpointed)
    struct display display; // scanout descriptor (display.h)
    bool stale;
    rgba8_t clut_view[256]; // materialized CLUT for the renderer
    uint8_t dac_view[3][256]; // the RAMDAC table per channel, for the direct-colour modes
    // machine.video -- the framebuffer node every display source exposes
    // (display_class.h).
    display_fb_node_t fb_node;
    struct object *video_node;
    // The clock the scan line is counted against (tnt_fb_scan_line).
    struct scheduler *sched;
    uint32_t cpu_hz;
} tnt_fb_t;

// === Platinum state (platinum.c) ============================================
// 128 x 32-bit registers on $10 centres, big-endian on the processor bus
// like Hammerhead's.  The DRAM bank registers and the display timing set
// live in the one file.
#define TNT_PLAT_REGS  128
#define TNT_PLAT_BANKS 8 // two banks per DIMM slot, four slots

typedef struct tnt_platinum {
    uint32_t reg[TNT_PLAT_REGS];
    uint8_t vbl_pending; // a retrace not yet acknowledged (line 30 held)
    uint8_t vbl_armed; // the retrace event is pending in the scheduler
    // DACula: the address register, the CLUT port's phase, the indexed
    // ("d2") register file and the palette.
    ramdac_seq_t dac;
    uint8_t dac_reg[256];
    // The CLUT, and the hardware cursor's eight-entry palette (the d1 port)
    // with its R/G/B phase over the shared address register.
    tnt_dac_pal_t pal;
    // What each bank holds (bytes; 0 = no DRAM) and where its storage
    // starts in host RAM.  Construction data, rebuilt from the profile.
    uint32_t bank_size[TNT_PLAT_BANKS];
    uint32_t bank_host_off[TNT_PLAT_BANKS];
    // The monitor on the sense lines, as the lines it straps to ground.
    uint8_t mon_grounded;

    // --- As built ----------------------------------------------------------
    uint32_t vram_size; // VRAM fitted (the board's vram_kb)
    tnt_fb_t fb; // its VRAM and the raster it scans
    memory_map_t *map; // the DRAM it decodes
    struct ppc *cpu;
    sched_event_t ev_vbl; // its event types (scheduler handles)
    struct tnt_gc *gc; // its retrace interrupt lands on Grand Central line 30 (connect)
    memory_interface_t window; // $F8000000, its register file
    memory_interface_t vram_if; // the $F1000000 aperture beyond the fitted VRAM
    memory_interface_t vhalf_if; // the 1 MB half bank seen through the 64-bit organisation
    // its node (the source of its log records)
    struct object *object;
} tnt_platinum_t;

// === Bandit / Chaos state (bandit.c) ========================================
// Per-bridge software-visible state: the config address latch and the two
// documented config registers of the bridge's own device-11 header.
typedef struct tnt_bandit {
    uint32_t base; // bridge window base (identifies the instance in logs)
    bool is_chaos; // Chaos: restricted config space, writes ignored
    bool claims_mem; // took the $90000000 memory window (Bandit 2 only)
    uint32_t cfg_addr; // config address port latch (LE value; 0 = idle)
    uint32_t mode_select; // config $50 (the $40 coherency bit latches)
    struct config *cfg; // back-pointer
    pci_bus_t *bus; // the generic bus this bridge fronts
    pci_device_t self_dev; // the bridge's own device-11 header
    memory_interface_t addr_if; // +$800000 port
    memory_interface_t data_if; // +$C00000 port
    // its node, bandit or chaos (the source of its log records)
    struct object *object;
} tnt_bandit_t;

#define TNT_MAX_BRIDGES 3 // Bandit 1, Bandit 2, Chaos

// === Grand Central state (grand_central.c) ==================================
// The interrupt block at +$20..$2C (LE), BoxID, and the banked NVRAM.
#define TNT_NVRAM_SIZE 0x2000u // 8 KB: 256 banks of 32 bytes

typedef struct tnt_gc {
    // Interrupt controller (little-endian bit numbering, bit 0 = LSB):
    // Events edge-latches source rising edges, Levels is the live source
    // picture.  Two clear modes (grand_central.c): mode 0 (power-on) has
    // the CPU line follow ((events | levels) & mask); a Clear write with
    // bit 31 — the NanoKernel's ifMode1Clear acknowledge — selects mode 1,
    // where the line follows (levels & mask) alone.
    uint32_t int_events;
    uint32_t int_mask;
    uint32_t int_levels; // live source levels (mirror of the source state)
    // The mode-1 output latch, PER SOURCE: a bit is set by that source's
    // enabled change and cleared by the $80000000 acknowledge, and the CPU
    // line follows `latch & mask`.  Per-source rather than a single flag
    // because masking a source has to quiet it: AIX services the fast/wide
    // controllers by polling and leaves their externals masked, so a single
    // sticky flag left the line asserted for a source the guest had
    // deliberately turned off and the machine took nothing but external
    // interrupts from then on.
    uint32_t int_latch;
    uint8_t int_mode1; // Clear-mode 1 selected (see above)
    uint8_t nvram_bank; // +$1D000 bank-select port (bank = offset / 32)
    uint8_t *nvram; // the store: gc.nvram's bytes (an nvram8k), past the saved registers

    // --- As built: outside the block ---------------------------------------
    pci_device_t dev; // its config presence (device 16 on Bandit 1); its header is in the block
    const struct tnt_board_desc *desc;
    struct config *machine; // the machine whose slots BoxID reports (pci_slot_device)
    struct ppc *cpu; // whose external interrupt it drives
    memory_map_t *map; // the RAM its DMA masters reach
    uint32_t ram_size;
    struct pci_bus *bus; // Bandit 1's: the island's mapping follows its lane mode
    // Its cells (typed pointers to its children): the PowerPC core's
    // low-speed chips the root moves under it, the DBDMA engine, the
    // SuperDrive and its controller, the MACE (Macintosh boards), the 53C94
    // and MESH, the DAVbus cell, and the Network Server's GBUS and LCD.
    ppc_core_t core;
    struct dbdma *dbdma;
    struct floppy *floppy;
    struct tnt_fdc *fdc;
    struct mace *mace; // NULL on the Network Servers
    uint32_t mace_tx_bytes; // bytes of the frame in flight on channel 2 (diagnostic, not saved)
    struct scsi_53c96 *scsi96;
    struct mesh *mesh; // NULL where the board has none
    struct tnt_sound *snd;
    tnt_gbus_t *gbus; // NULL on the Macintosh boards
    tnt_lcd_t *lcd;
    struct object *nvram_object; // its store's node (gc.nvram)
    // The RAMDAC at +$1B000: the board's video chip (the board's connect),
    // and Control, whose port the NVRAM's saved depth is for.
    const tnt_dac_ops_t *dac;
    void *dac_chip;
    struct tnt_control *control;
    // The ESCC's DBDMA ports (4/5 = A tx/rx, 6/7 = B tx/rx; runtime/
    // escc_dbdma.c), wired in connect.
    escc_dbdma_t escc_dma;
    // Its byte decode: the range table bound to its VIA and SCC.  Host
    // pointers, never checkpointed.
    board_io_t io;
    memory_interface_t interface; // $F3000000 island (128 KB)
} tnt_gc_t;

// Grand Central interrupt numbers (little-endian bit positions; the same
// numbers appear in the device tree's AAPL,interrupts properties).  DBDMA
// channels are numbers 0-10; device interrupts follow.
#define TNT_INT_SCSI0 12 // 53C94 chip
#define TNT_INT_MESH  13 // MESH chip
#define TNT_INT_MACE  14 // MACE Ethernet chip
#define TNT_INT_SCCA  15 // SCC channel A
#define TNT_INT_SCCB  16 // SCC channel B
#define TNT_INT_AWACS 17 // AWACS codec
#define TNT_INT_VIA1  18 // VIA1/Cuda cascade (60 Hz tick, ADB, timers)
#define TNT_INT_SWIM3 19 // SWIM3 chip
#define TNT_INT_NMI   20 // External Int 0 — the NanoKernel's IPL-7 bit
// Control video VBL.  An earlier interrupt map guessed 30, but the
// shipping System's video driver is authoritative: right as it writes
// Control INTR_ENA it toggles GC mask BIT 26 through the kernel's
// Enable/DisableInterruptSource path (live at 962.6M of the 7.6 boot,
// mask writes at $FFE68D5C/$FFE68DE8) — the VCI/control interrupt rides
// line 26.  With the pulse on 30 the driver's VBL never delivered, the
// cursor task chain stayed dead, and the Finder had no mouse pointer.
#define TNT_INT_VBL 26

// === AWACS state (awacs.c) ==================================================
// The Grand Central sound face is the shared DAVbus cell (core/peripherals/
// davbus.c): the register block and channel-8 pacing state are its davbus_t,
// checkpointed whole; awacs.c wires it to this family.
typedef davbus_t tnt_awacs_t;

// === Control video state (control.c) ========================================
// Control (343S1154) is PCI device 11 on the Chaos display bus: a 4 KB
// register block behind config BAR $14 and a 64 MB VRAM aperture behind
// BAR $18 (both assigned by Open Firmware inside the $90000000 VCI memory
// space), 32 little-endian 32-bit registers on $10 centres, plus the
// RaDACal RAMDAC whose byte registers sit in GRAND CENTRAL at +$1B000.
#define TNT_CONTROL_REGS 32
#define TNT_VRAM_SIZE    0x400000u // 4 MB: two 2 MB banks, both populated

typedef struct tnt_control {
    // The BAR latches ($14 = registers, $18 = VRAM aperture) live in the
    // generic config header now (its card's, tnt_control_t.dev), which also
    // owns the sizing mask and the decode.  What stays here is the chip.
    // The register file (index = offset/$10)
    uint32_t reg[TNT_CONTROL_REGS];
    uint8_t vbl_pending; // intr_stat: a VBL edge not yet acknowledged
    uint8_t vbl_armed; // the frame event is pending in the scheduler
    // RaDACal (byte registers on $10 centres at GC +$1B000)
    ramdac_seq_t rad; // +$00 index register (CLUT entry / misc register), CLUT port phase
    uint8_t rad_ctrl; // misc $20: depth control (bits 3:2 = 8/16/32 bpp)
    uint8_t rad_bank; // misc $21: VRAM bank select
    uint8_t rad_misc[2]; // misc $10/$11 (cursor, cleared on mode set)
    uint8_t rad_reg[256]; // every other misc index: latched, read back
    tnt_dac_pal_t pal; // the CLUT and the cursor palette (+$10 port; its phase, the index is rad's)
    // The pixel-clock synthesiser (Cuda I2C device $50, subaddresses 1..3):
    // divisor p0, multiplier p1, post-scale exponent p2.  Zero = unprogrammed.
    uint8_t clk[3];
    // CPU-cycle stamp of the raster's last vertical blank (the VBL event, or
    // the arm that schedules it): VCOUNT counts from it, so the counter and
    // the VBL interrupt share one phase.
    uint64_t vbl_origin;
    // The monitor on the sense lines, as the lines it straps to ground
    // (bits {A,B,C} = {2,1,0}): the built-in port's `monitor=` pick.
    uint8_t mon_grounded;

    // --- As built: outside the block ---------------------------------------
    // Its VRAM and the raster it scans, where the board seats its card (the
    // VCI slot's BUILTIN entry, or the 9500's stand-in); none where Control
    // stands down or is only the clock synthesiser (the board's own).
    tnt_fb_t fb;
    pci_device_t *dev; // its card on the Chaos bus, or NULL
    struct tnt_gc *gc; // its VBL lands on Grand Central line 26 (the board's connect)
    struct ppc *cpu;
    sched_event_t ev_vbl; // its event types (scheduler handles)
    memory_interface_t regs_if; // BAR $14 (register block)
    memory_interface_t vram_if; // BAR $18 (VRAM aperture)
} tnt_control_t;

// hw_profile_t.builtin_video for the machines with Control (control.c): the
// registry publishes and validates `monitor=` through it.
extern const builtin_video_desc_t tnt_builtin_video;

// === MESH state (mesh.c) ====================================================
// MESH (343S1146) — Apple's fast internal-bus SCSI cell: sixteen
// byte-wide registers on $10 centres at island +$18000, a 16-byte FIFO
// for the non-data phases, and DBDMA channel 10 for the data phases.
// The register core drives the shared bus/target model through the same
// scsi_external_* API the 53C96 front-end uses.
#define TNT_MESH_FIFO 16

// The MESH controller now lives in core/peripherals/scsi_mesh.[ch], with the
// same shape as the 53C96: an opaque handle, its own lifecycle, its own
// checkpoint.  tnt.c holds one.
#include "scsi_mesh.h"

// The MACE Ethernet core is the shared Curio model (core/peripherals/
// mace.c); tnt_mace.c wires it to Grand Central.
#include "mace.h"

// === The board ==============================================================

// The floppy controller's object: the shared SWIM3 model behind Grand
// Central +$15000, fed by DBDMA channel 1 through the shared byte ring and
// port (runtime/swim3_dbdma.c).  The chip's prefix and the ring are plain
// data, checkpointed; the chip's pointer tail and the port are bound once,
// in Grand Central's connect.
typedef struct tnt_fdc {
    swim3_t swim3;
    swim3_dbdma_t fdport;
} tnt_fdc_t;

// machine.board: the glue that decodes the CPU bus -- the ROM, the rest of
// the Chaos window -- with typed pointers to its chips (its children): the
// memory controller (Hammerhead, or the 7200's Platinum), the bridges (Chaos
// first where there is one, then the Bandits), Grand Central behind the
// first Bandit, and Control where the board has its node.
typedef struct tnt_board {
    const struct tnt_board_desc *desc;
    tnt_hammerhead_t *hh; // NULL on the 7200
    tnt_platinum_t *plat; // the 7200's; NULL elsewhere
    tnt_bandit_t *bridge[TNT_MAX_BRIDGES];
    int bridge_count;
    tnt_gc_t *gc;
    // Control: machine.board.display_bridge.display's where the board has
    // the node; else the synthesiser behind Cuda's I2C address $50, which the
    // board's own block carries (a Network Server, the 7200).
    tnt_control_t *control;
    tnt_control_t synth;
    memory_interface_t chaos_probe_interface; // unclaimed Chaos window (logged)
    // its node, machine.board (the source of its log records)
    struct object *object;
} tnt_board_t;

static inline const tnt_board_desc_t *tnt_board(config_t *cfg) {
    return (const tnt_board_desc_t *)cfg->machine->board;
}

// The board, for what is handed the machine (the island's rows): the machine's
// `board` child.
tnt_board_t *tnt_board_of(config_t *cfg);

// === tnt.c ==================================================================

extern const struct object_build_ops tnt_family;

// The configuration's records in Grand Central's NVRAM, written by its
// construct over the factory store `nv` (config_seed.h).
struct machine_build_params;
void tnt_nvram_seed(uint8_t *nv, const struct machine_build_params *p);

// The Power Macintosh boards' storage: the internal MESH bus with two (7500)
// or three (8500, 9500) bays, and the default hard disk (tnt.c).
extern const storage_bus_decl_t tnt_storage_7500[];
extern const storage_bus_decl_t tnt_storage_8500[];
extern const storage_device_decl_t tnt_default_storage[];

// The Shiner backplane, shared by both Network Server profiles (tnt.c).
// See the derivation there -- and the five reasons it is not the 9500's.
extern const pci_slot_decl_t ans_pci_slots[];

// Tables more than one model shares byte for byte (tnt.c): the one-Bandit
// PCI topology (7500, 8500 and their 1997 successors), the six-slot
// two-Bandit topology of the 9500 (and 9600), the Power Macintosh DIMM
// totals and the Network Servers' DIMM totals.
extern const pci_slot_decl_t tnt_pci_slots_1bandit[];
// The object that decodes each of the family's PCI buses, by bus index
// (hw_profile_t.pci_bus_places): Bandit 1, Bandit 2, Chaos.
extern const char *const tnt_pci_bus_places[];
extern const pci_slot_decl_t tnt_pci_slots_9500[];
extern const uint32_t tnt_ram_options_kb[];
extern const uint32_t ans_ram_options_kb[];

// A Power Macintosh PCI socket: slot n, lettered `name_` (label and the
// ROM's `slot-names` detail), filled n-th, at IDSEL `dev_` on `bus_` with its
// strapped INTA-D lines on Grand Central external `irq_`; `card_` is the
// factory card, NULL for none.
#define TNT_MAC_SOCKET(n_, name_, bus_, dev_, irq_, card_)                                                             \
    {.slot = (n_),                                                                                                     \
     .kind = PCI_SLOT_SOCKET,                                                                                          \
     .label = "PCI slot " name_,                                                                                       \
     .detail = name_,                                                                                                  \
     .default_card = (card_),                                                                                          \
     .fill_order = (n_),                                                                                               \
     .bus = (bus_),                                                                                                    \
     .device = (dev_),                                                                                                 \
     .int_line = (irq_)}

// Bandit 1's three Macintosh sockets, A1/B1/C1: IDSEL 13/14/15 (the ROM's
// own `slot-names` bitmask, $0000E000, on the bandit node) with their
// strapped INTA-D lines on Grand Central externals 23/24/25 (Apple's 9500
// external-interrupt table).  Every Power Macintosh board's table opens
// with them; `a1_card_` is the factory card in A1, NULL for none.
// clang-format off
#define TNT_BANDIT1_SOCKETS(a1_card_)                                                                                  \
    TNT_MAC_SOCKET(1, "A1", TNT_PCI_BUS_1, 13, 23, a1_card_),                                                          \
    TNT_MAC_SOCKET(2, "B1", TNT_PCI_BUS_1, 14, 24, NULL),                                                              \
    TNT_MAC_SOCKET(3, "C1", TNT_PCI_BUS_1, 15, 25, NULL)
// clang-format on

// The Power Macintosh boards' DIMM totals from 16 MB: the totals
// Hammerhead's four-pair carve maps today (DIMMs of at most 64 MB); larger
// and odd totals wait on the carve.  A list for initialisers, without its
// terminating 0.
#define TNT_RAM_TOTALS_KB                                                                                              \
    16384, 24576, 32768, 40960, 49152, 57344, 65536, 73728, 81920, 90112, 98304, 106496, 114688, 122880, 131072,       \
        139264, 147456, 155648, 163840, 172032, 180224, 188416, 196608, 204800, 212992, 221184, 229376, 237568,        \
        245760, 262144, 270336, 278528, 286720, 294912, 303104, 311296, 327680, 335872, 344064, 360448, 393216,        \
        401408, 409600, 425984, 458752, 524288

// === The Macintosh profiles' shared fields ==================================
// What every Power Macintosh TNT profile (pm7200 ... pm9600) carries
// identically: a 32-bit bus, the 4 MB ROM, LocalTalk, the one internal
// SuperDrive, the TNT family and its NVRAM check.  A model file includes
// of_nvram.h and slot_tables.h for the names it expands to.
#define TNT_MAC_PROFILE_COMMON                                                                                         \
    .address_bits = 32, .rom_size = 0x400000, .appletalk = true, .floppy_slots = mac_floppy_slots_1hd,                 \
    .floppy_path = "machine.board.pci_bridge[0].gc.floppy", .family = &tnt_family,                                     \
    .of_nvram_check = of_nvram_check_tnt
// What both Network Server profiles carry identically.
#define ANS_PROFILE_COMMON                                                                                             \
    TNT_CPU_604, .address_bits = 32, .ram_default = 0x4000000, .ram_max = 0x20000000, .rom_size = 0x400000,            \
        .ram_options = ans_ram_options_kb, .floppy_slots = mac_floppy_slots_1hd,                                       \
        .floppy_path = "machine.board.pci_bridge[0].gc.floppy", .default_storage = ans_default_storage,                \
        .appletalk = true, .builtin_video = &ans_builtin_video, .cdrom_drive = &scsi_cd_drive_applecd_600i,            \
        .pci_slots = ans_pci_slots, .pci_bus_places = tnt_pci_bus_places, .family = &tnt_family
// The processor cards.  The 1997 boards' 604e cards (7300/7600/8600/9600)
// run on the 604 core with its default PVR ($0004), not the 604e's
// ($0009): POST times a 604e through HID1's PLL configuration, which the
// core does not model on the 604 class; under a 604 PVR it takes the 1995
// path.
#define TNT_CPU_601 .cpu_model = CPU_MODEL_PPC601, .mmu_kind = MMU_PPC_601
#define TNT_CPU_604 .cpu_model = CPU_MODEL_PPC604, .mmu_kind = MMU_PPC_604

// The Network Servers' shared front backplane on fast/wide 0 (tnt.c), as
// one storage_bus_decl_t initialiser; the second controller is the same
// initialiser over each model's own bays (ANS_STORAGE_BUS1) -- that is where
// the bays differ.  And their default devices.
extern const storage_bay_decl_t ans_bays_bus0[];
extern const storage_device_decl_t ans_default_storage[];
// The Network Servers' options (keyswitch; the 700's power supplies) and
// their built-in video (the Cirrus Logic 54M30).
extern const config_option_decl_t ans500_options[];
extern const config_option_decl_t ans700_options[];
extern const builtin_video_desc_t ans_builtin_video;
#define ANS_SCSI_DETAIL "Fast and wide SCSI-2 \xc2\xb7 Symbios 53C825A"
#define ANS_STORAGE_BUS0                                                                                               \
    {.path = "machine.board.pci_bridge[0].scsi[0].bus",                                                                \
     .label = "Internal SCSI bus 0",                                                                                   \
     .detail = ANS_SCSI_DETAIL,                                                                                        \
     .kind = STORAGE_KIND_SCSI,                                                                                        \
     .wide = true,                                                                                                     \
     .units = MAC_SCSI_UNITS,                                                                                          \
     .reserved = 0x80u,                                                                                                \
     .bays = ans_bays_bus0,                                                                                            \
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,                                                                       \
     .startup_ok = true}
// Fast/wide 1 over the model's `bays_`: any ID 0-6 (a bay is a physical
// place, not an ID), and not startable from the record (see ans500.c).
#define ANS_STORAGE_BUS1(bays_)                                                                                        \
    {.path = "machine.board.pci_bridge[0].scsi[1].bus",                                                                \
     .label = "Internal SCSI bus 1",                                                                                   \
     .detail = ANS_SCSI_DETAIL,                                                                                        \
     .kind = STORAGE_KIND_SCSI,                                                                                        \
     .wide = true,                                                                                                     \
     .units = MAC_SCSI_UNITS,                                                                                          \
     .reserved = 0x80u,                                                                                                \
     .bays = (bays_),                                                                                                  \
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD}

// === hammerhead.c ===========================================================

// machine.board.hammerhead: the register file and the DIMM inventory, its
// window at $F8000000 and its claim on the DRAM decode space.
extern const struct class_desc tnt_hammerhead_class;
// Power-on register state (and the DIMM inventory, carved again).
void tnt_hh_reset(tnt_hammerhead_t *hh);

// === bandit.c ===============================================================

// Build all bridge instances (per the board's bandit_count): the config
// ports, one generic PCI bus per bridge, each bridge's own device-11 header
// and the PCI I/O windows, each bus with the cards of the slots behind its
// bridge, and Grand Central's config presence on Bandit 1's.
void tnt_bandit_init(tnt_board_t *b, config_t *cfg);
void tnt_bandit_reset(tnt_board_t *b); // power-on: idle latches, straight lanes
void tnt_bandit_delete_bus(tnt_bandit_t *b); // the bridge object's destroy
void tnt_bandit_bus_reset(tnt_board_t *b); // PCI RST# for the bridges' own devices
void tnt_bandit_tick_vbl(config_t *cfg); // VBL to the slot cards
// The PCI memory windows, claimed once the buses hold their cards: which bridge
// owns $90000000 depends on whether the VCI bus seated anything.
void tnt_bandit_claim_memory(tnt_board_t *b);

// === awacs.c ================================================================

// The AWACS cell as the build engine makes it: Grand Central's child `sound`,
// a node of sound_class_named("davbus"), its block the register file.
typedef struct tnt_sound {
    davbus_host_t host; // the cell's wiring (not checkpointed)
    tnt_awacs_t regs;
} tnt_sound_t;
extern const struct object_build_ops tnt_awacs_build_ops;
void tnt_awacs_connect(tnt_gc_t *gc); // the DBDMA ch-8/9 ports
void tnt_awacs_reset(tnt_sound_t *snd); // power-on register state
// Island access for the +$14000 block (little-endian register domain).
uint32_t tnt_awacs_read32(tnt_sound_t *snd, uint32_t offset);
void tnt_awacs_write32(tnt_sound_t *snd, uint32_t offset, uint32_t value);

// === swim3.c (tnt) ==========================================================
// The floppy: Grand Central +$15000 on $10 centres, interrupt 19, DBDMA
// channel 1.  The controller's object (machine.board.pci_bridge[0].gc.floppy.fdc)
// registers its events at construction; Grand Central's connect binds it to
// the drive and channel 1.
extern const struct class_desc tnt_fdc_class;
void tnt_swim3_connect(tnt_gc_t *gc);
uint8_t tnt_swim3_read(tnt_fdc_t *fdc, uint32_t off); // off from +$15000
// The same register without the read's side effects (an inspection).
uint8_t tnt_swim3_peek(tnt_fdc_t *fdc, uint32_t off);
void tnt_swim3_write(tnt_fdc_t *fdc, uint32_t off, uint8_t value);

// === tnt_mace.c =============================================================
// The MACE Ethernet: Grand Central +$11000 on $10 centres, interrupt 14,
// transmit on DBDMA channel 2 and receive on channel 3, no wire behind it
// (transmitted frames complete and vanish; nothing is received).  connect
// wires the core (an object of its own) to its interrupt and attaches the
// two channel ports.
void tnt_mace_connect(tnt_gc_t *gc);
void tnt_mace_reset(tnt_gc_t *gc);
uint8_t tnt_mace_read(tnt_gc_t *gc, uint32_t off); // off from +$11000
uint8_t tnt_mace_peek(tnt_gc_t *gc, uint32_t off); // no read-to-clear
void tnt_mace_write(tnt_gc_t *gc, uint32_t off, uint8_t value);

// === platinum.c =============================================================

// The Catalyst board's Platinum (machine.board.platinum): register window,
// DRAM decode, VRAM aperture, DACula and the display it scans.
extern const struct class_desc tnt_platinum_class;
// The built-in port of a Platinum board (monitor= choices).
extern const builtin_video_desc_t tnt_platinum_video;
// Bus reset: power-on registers (VRAM survives).
void tnt_plat_reset(tnt_platinum_t *p);
// The host frame: re-composite, mark the frame dirty.
void tnt_plat_host_vbl(tnt_platinum_t *p);
// The platinum class's display: its raster (it is no slot device).
display_t *tnt_plat_display(tnt_platinum_t *p);

// === control.c ==============================================================

// Control is a registered PCI card kind ("tnt_control", BUILTIN attach, the
// 9500's BUILTIN_FALLBACK stand-in): the machine's slot table names it as
// the display bridge's soldered function, machine.board.display_bridge.
// display, one object whose device data is the chip (tnt_control_t).  Its
// card's init starts the chip (tnt_control_start); where it stands down or
// the board has none, the board keeps only its clock synthesiser.
// Its registers at power-on, with no card (the state the board's own
// synthesiser instance starts in).
void tnt_control_init_chip(tnt_control_t *c, config_t *cfg);
// The card the VCI slot seats as Control, or NULL (a Network Server, a 7200,
// or a 9500 whose sockets supply the display).
pci_device_t *tnt_control_card(config_t *cfg);
// Its card kind (the registry's, pci.c).
extern const struct pci_card_kind tnt_control_kind;
// Start the chip on its device (the card's init): VRAM, display and BAR
// backings, at the sense `sense` its seat gave the port.  0 on success, -1
// when the VRAM could not be had.  The board's connect resets it once Grand
// Central, which takes its VBL, is joined.
int tnt_control_start(tnt_control_t *c, pci_device_t *dev, config_t *cfg, uint8_t sense);
void tnt_control_reset(tnt_control_t *c); // power-on registers (VRAM survives)
void tnt_control_host_vbl(tnt_control_t *c); // the host frame: re-composite, mark the frame dirty
// The pixel-clock synthesiser on Cuda's I2C bus (the write hook of the board's
// cuda_connect_i2c; its context the chip).
bool tnt_control_i2c_write(void *ctx, uint8_t slave, const uint8_t *data, int len);
// The chip's block: its registers (the strap excluded) and its VRAM where it
// has a card -- also what the board saves for its synthesiser instance.
void tnt_control_save(tnt_control_t *c, checkpoint_t *cp);
void tnt_control_load(tnt_control_t *c, checkpoint_t *cp);
// Pure: the records at the read position are the ones tnt_control_save
// writes -- the registers, and the VRAM where the chip has a card (`vram`) --
// each its size in this build, and they end the block.
bool tnt_control_check(checkpoint_t *cp, const char *path, bool vram);
// The chip's teardown: its VRAM and display buffers, and machine.video.
void tnt_control_free(tnt_control_t *c);

// === tnt_fb.c ===============================================================
// The half of the on-board video Control and Platinum share (tnt_fb.c): each
// chip owns its tnt_fb_t.

// The RAMDAC control register's hardware-cursor enable (RaDACal misc $20,
// DACula index $20; bits 3:2 there are the depth).
#define TNT_DAC_CURSOR_ON 0x02u
// The retrace period while the raster is unprogrammed, and the band outside
// which a computed period is a mode line caught half-written.
#define TNT_VBL_FALLBACK_NS (1000000000ull / 60u)
#define TNT_VBL_MIN_NS      4000000ull // 250 Hz
#define TNT_VBL_MAX_NS      40000000ull // 25 Hz

// The address (+$00), cursor-palette (+$10) and CLUT (+$30) ports; the
// indexed register port (+$20) is the chip's own.  A read steps the data
// ports' phase unless `peek`; a write returns true when it completed a CLUT
// entry, storing its index in *clut_idx.
uint8_t tnt_dac_port_read(ramdac_seq_t *addr, tnt_dac_pal_t *pal, uint32_t offset, bool peek);
bool tnt_dac_port_write(ramdac_seq_t *addr, tnt_dac_pal_t *pal, uint32_t offset, uint8_t value, uint8_t *clut_idx);
// The depth the control register's bits 3:2 select (8/16/32 bpp).
uint32_t tnt_fb_bpp(uint8_t ctrl);
pixel_format_t tnt_fb_format(uint8_t ctrl);
// Point the display descriptor at the CLUT (8 bpp) or the per-channel DAC
// table (direct colour) for the depth `ctrl` selects.
void tnt_fb_refresh_clut(tnt_fb_t *fb, const tnt_dac_pal_t *pal, uint8_t ctrl);
// Composite the hardware cursor (when `ctrl` enables it) over the scan that
// starts `base` bytes into VRAM, of which `vram_size` bytes are fitted;
// display.bits moves to the composite when it is drawn.  `cursor_x` is the
// raw X register pair.
void tnt_fb_compose(tnt_fb_t *fb, const tnt_dac_pal_t *pal, uint8_t ctrl, uint32_t cursor_x, uint64_t base,
                    uint32_t vram_size);
// The retrace period of an htotal x vtotal raster at `dot_hz` (nonzero), or
// the nominal fallback when that falls outside the plausible band.
uint64_t tnt_fb_period_ns(uint64_t htotal, uint64_t vtotal, uint64_t dot_hz);
// The scan line (0..vtotal-1) the CPU clock puts a `frame_ns` raster at;
// false while the machine has no clock.
bool tnt_fb_scan_line(const tnt_fb_t *fb, uint64_t frame_ns, uint32_t vtotal, uint64_t origin, uint32_t *line);
// VRAM, the blank stub and the composite buffer (TNT_VRAM_SIZE each), and the
// clock the scan line counts against; -1, logged and with nothing held, when
// out of memory (its record from `owner`, the chip's node, or NULL).
int tnt_fb_alloc(tnt_fb_t *fb, config_t *cfg, const char *chip, struct object *owner);
// machine.video over the chip's descriptor and scan-base reporters (their
// owner the chip).
void tnt_fb_attach_node(tnt_fb_t *fb, display_t *(*resolve)(void *owner), uint64_t (*base)(void *owner), void *owner,
                        const char *label);
// Detach machine.video and free the three buffers.
void tnt_fb_free(tnt_fb_t *fb);

// === grand_central.c ========================================================

// Grand Central as the build engine makes it (machine_build.h):
// machine.board.pci_bridge[0].gc (its store, gc.nvram, is an nvram8k), with
// its cells as its children.
struct class_desc;
extern const struct class_desc tnt_gc_class;
void tnt_gc_reset(tnt_gc_t *gc); // power-on state (NVRAM contents survive)
// Seat Grand Central's config presence at device 16 on Bandit 1's bus.
void tnt_gc_pci_attach(tnt_gc_t *gc, pci_bus_t *bus);
// Hand Grand Central the PowerPC core's low-speed cells the root moved under
// it: its VIA and SCC island rows and the ESCC's DBDMA ports (the root's
// connect).
void tnt_gc_take_core(tnt_gc_t *gc, const ppc_core_t *core, const char *model);
// Install the island's byte decode table (its construct; the VIA and SCC
// rows are bound by tnt_gc_take_core).
void tnt_gc_io_install(tnt_gc_t *gc, struct config *cfg);
// Island dispatch ($F3000000, offsets 0..$1FFFF).  Byte-wide cells decode
// bytes only; the 32-bit LE registers (interrupt block, BoxID) decode
// longwords only.
uint8_t tnt_gc_read8(tnt_gc_t *gc, uint32_t offset);
uint8_t tnt_gc_peek8(tnt_gc_t *gc, uint32_t offset); // side-effect-free (memory_interface_t.peek_*)
void tnt_gc_write8(tnt_gc_t *gc, uint32_t offset, uint8_t value);
uint32_t tnt_gc_read32(tnt_gc_t *gc, uint32_t offset);
uint32_t tnt_gc_peek32(tnt_gc_t *gc, uint32_t offset); // side-effect-free
void tnt_gc_write32(tnt_gc_t *gc, uint32_t offset, uint32_t value);
// Level-sensitive source line n (0..30): updates Levels, edge-latches into
// Events on assertion, recomputes the CPU line.
void tnt_gc_set_source(tnt_gc_t *gc, int n, bool level);
// The receivers of VIA1's and the SCC's interrupt lines (their context Grand
// Central).
void tnt_gc_via1_irq(void *gc, bool active);
void tnt_gc_scc_irq(void *gc, bool active);

// Control's display node's `depth`: the depth its driver saved in the NVRAM
// (8/16/32; 0 before the first save), read at boot (grand_central.c).
struct object;
struct member;
value_t tnt_gc_attr_control_depth(struct object *self, const struct member *m);
value_t tnt_gc_attr_control_depth_set(struct object *self, const struct member *m, value_t in);
// Momentary event on line n (edge-latch only; Levels untouched).
void tnt_gc_pulse_event(tnt_gc_t *gc, int n);
// Recompute the CPU external line for the selected clear mode (grand_central.c).
void tnt_gc_recompute(tnt_gc_t *gc);
// Pull the battery: the store goes back to what a new board carries
// (blank on the Network Server).
void tnt_nvram_clear(tnt_gc_t *gc);

// Board Register 1 / BoxID as software reads it: the board straps, the live
// PCI slot-presence pins, and (on a Network Server) the GBUS top byte.
uint32_t tnt_gc_boxid(tnt_gc_t *gc);

// === gbus.c (GBUS device 3's non-LCD registers; lcd.c routes them here) ====

void tnt_gbus_tben_write(tnt_gbus_t *g, uint16_t value);
uint16_t tnt_gbus_tben_read(tnt_gbus_t *g);
void tnt_gbus_misc_write(tnt_gbus_t *g, uint16_t value);
uint16_t tnt_gbus_misc_read(tnt_gbus_t *g);

#endif // GS_MACHINES_TNT_H
