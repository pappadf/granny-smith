// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ans500.c
// Apple Network Server 500/132 ("Shiner LE", February 1996) — Apple's only
// non-Macintosh computer, and the first machine in this repository whose
// primary operating system is a commercial Unix (AIX 4.1.5 for Apple
// Network Servers).  132 MHz MPC604 on a 44 MHz processor bus, 512 KB
// L2 cache DIMM, 32 MB of parity DRAM in eight slots, six PCI slots split
// 2/4 across two Bandits, seven hot-swap SCSI bays, single 325 W supply.
//
// The board is a Power Macintosh 9500 with the Macintosh removed.  Apple
// says so itself, in the first paragraph of its own developer note:
//
//   "This specification is unfortunately not one-stop shopping, owing to
//    the architectural origins of the Network Servers in the PowerMac 9500
//    family.  Therefore much of the hardware detail which is fully
//    documented in the PowerMac family is not repeated here.  Instead,
//    unique hardware interfaces are described."
//   (Apple, "Network Server Hardware Developer Notes", 1996, §1.)
//
// So this profile is a DELTA over pm9500.c: same Hammerhead, same two
// Bandits, same Grand Central and its entire internal subtree, same DBDMA,
// same 53C94 external bus, same Cuda/ADB/ESCC/AWACS.  What changes is
// enumerated in tnt.h's tnt_board_desc_t and, for the parts a profile
// carries, right here — the interrupt rewiring, the slot map, and the four
// board facts (no MESH, GBUS present, parity DRAM, L2 size).
//
// The ROM is Apple's production Open Firmware 1.1.22 ($962F6C13); it has
// no Mac OS Toolbox at all and refuses to boot Mac OS.  The 2.0 prototype
// ROM ($49B2BE8F) is the mirror image — Mac OS only, no AIX — and both
// identify against the same hardware model (rom.c).

#include "slot_tables.h"
#include "tnt.h"

// ============================================================
// What both Network Servers carry (the 700, ans700.c, takes these too)
// ============================================================

// The Network Servers' front backplane: "seven slots with hot swap.  It is
// expected (but not required) that slot 0 will be a CD ROM."  Bay numbering
// runs top to bottom with 0 uppermost, and the production ROM's own device
// aliases settle which controller owns which bay -- `disk0`..`disk3` resolve
// through `/bandit/53c825@11` (bus 0), `disk4` onward through `@12` (bus 1).
// Open Firmware's default boot device is disk2:aix, bay 2.
//
// The second controller's table is deliberately NOT shared: the 700 hangs two
// rear bays off it and the 500 does not, and that is the "More drive Bays"
// half of Apple's own four-way split between the models (Network Server
// Hardware Developer Notes, 1996, S1.1.2).
const storage_bay_decl_t ans_bays_bus0[] = {
    {.unit = 0, .label = "Front bay 0"},
    {.unit = 1, .label = "Front bay 1"},
    {.unit = 2, .label = "Front bay 2"},
    {.unit = 3, .label = "Front bay 3"},
    {0},
};

// The CD-ROM drive in front bay 0, the hard disk in front bay 2.
const storage_device_decl_t ans_default_storage[] = {
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_CD},
    {.bus = 0, .unit = 2, .type = STORAGE_DEV_HD},
    {0},
};

// The front keyswitch, a construction input (gbus.c): Apple's position
// names, Unlocked by default -- the machine's normal running position.
const config_value_decl_t ans_keyswitch_values[] = {
    {.id = ANS_KEY_ID_UNLOCKED, .label = "Unlocked"},
    {.id = ANS_KEY_ID_SERVICE, .label = "Service"},
    {.id = ANS_KEY_ID_LOCKED, .label = "Locked"},
    {.id = NULL},
};

const config_option_decl_t ans500_options[] = {
    ANS_KEYSWITCH_OPTION,
    {.id = NULL},
};

// The Cirrus Logic 54M30's VGA port: a multisync monitor the guest drives at
// its own choice of raster, so there is no monitor to pick (the 54M30 kind's
// one row).
const builtin_video_desc_t ans_builtin_video = {
    .detail = "Cirrus Logic 54M30",
    .default_monitor = "vga",
    .slot_monitors = true,
};

// The Network Servers' DIMM totals (500 and 700).  Eight DIMM slots in four interleaved bank pairs (against the 9500's
// twelve), and a hard 512 MB ceiling that is a ROM DECODE limit, not a
// Hammerhead one: "Production ROMs through (TBD) August 1996? provide
// decoding of up to 512 Mbytes" (the Network Server developer note, §5), and the documented failure
// mode above it is a HANG during the RAM test rather than a clean error.
// Being less permissive than the silicon is the faithful choice here.
const uint32_t ans_ram_options_kb[] = {16384,  32768,  49152,  65536,  81920,  98304,  114688, 131072, 147456, 163840,
                                       180224, 196608, 212992, 229376, 245760, 262144, 278528, 294912, 311296, 327680,
                                       344064, 360448, 393216, 409600, 425984, 458752, 524288, 0};

// The Shiner backplane -- the PCI topology of BOTH Network Servers, which
// share one board ("Shiner LE" = 500/132, "Shiner HE" = 700/150).  The two
// models differ only in clock, L2 size, supply count and drive bays; not one
// of those is visible here, which is why this is one table and not two.
//
// It is NOT the 9500's, despite the ANS being a 9500 derivative everywhere
// else (same Hammerhead, same two Bandits, same Grand Central).  Before
// merging this with tnt_pci_slots_9500, note that all five of these differ:
//
//   * the split is 2/4 across the Bandits, not 3/3
//   * bus 2 carries a FOURTH IDSEL (16) that no Power Macintosh uses
//   * bus 1 IDSEL 15 is a soldered VIDEO device here, a socket ("C1") there
//   * three builtins (VIDEO + two 53C825As) against the Power Macs' one VCI,
//     because MESH is gone and video moved onto the bus
//   * the slots are numbered 1-6 (the firmware's slot-names are the detail),
//     not lettered A1..F2
//
// PCI topology (Apple, ibid., §4.6.2 and §7.1.1; independently confirmed by
// the six per-slot Open Firmware boot commands printed in "Using the PCI
// RAID Card").  Two facts here are boot-critical and are pure data:
//
//   * The split is 2/4, not the 9500's 3/3: "The Network Server uses two
//     separate PCI buses for on-board I/O (and two slots) and card
//     expansion (four slots)" — "For PCI Bus 2, PCI Slot 3 is moved to the
//     second Bandit."  Bandit 1 therefore carries SIX devices with no
//     PCI-to-PCI bridge: two sockets plus the 54M30, Grand Central and both
//     53C825As.
//   * A slot's interrupt does NOT follow its bridge.  Slot 3 sits on Bandit
//     2 but keeps EXT5 (ANS_INT_SLOT3) — the line a 9500 gives Bandit 1's
//     third slot.  Deriving the line from the bus is wrong for exactly one
//     slot, which is the worst possible failure shape, so the map is data.
//
// Apple gives IDSELs in DECIMAL in §4.6.2/§7.1.1 and the matching unit
// addresses in HEX in Listing 6-1 and the RAID boot commands; `device`
// below is the decimal IDSEL AD line, which is what the config-cycle
// encoding wants.
//
// The DETAILS are the ROM's own slot names, read out of each bridge node's
// `slot-names` property under Open Firmware: Bandit 1 publishes
// `00006000 "SLOT1_PCI0" "SLOT2_PCI0"` and Bandit 2 publishes
// `0001E000 "SLOT3_PCI1" "SLOT4_PCI1" "SLOT5_PCI1" "SLOT6_PCI1"`.  Note
// the bus number in the string is ZERO-based while Apple's own prose and
// its `pci1`/`pci2` device aliases are one-based — which is why the
// worked example in the Software Developer Notes shows a slot-SIX card as
// `SLOT6_PCI1` and not `SLOT6_PCI2`.  The bitmask halves also confirm the
// 2/4 split and the IDSELs: bits 13-14 on the first bridge, 13-16 on the
// second.  Apple's recommended order for adding cards is slot 6 first (slot 1
// is kept for the RAID card), which `fill_order` records.
const pci_slot_decl_t ans_pci_slots[] = {
    {.slot = 1,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 1",
     .detail = "SLOT1_PCI0",
     .fill_order = 6,
     .bus = TNT_PCI_BUS_1,
     .device = 13,
     .int_line = ANS_INT_SLOT1},
    {.slot = 2,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 2",
     .detail = "SLOT2_PCI0",
     .fill_order = 5,
     .bus = TNT_PCI_BUS_1,
     .device = 14,
     .int_line = ANS_INT_SLOT2},
    {.slot = 3,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 3",
     .detail = "SLOT3_PCI1",
     .fill_order = 4,
     .bus = TNT_PCI_BUS_2,
     .device = 13,
     .int_line = ANS_INT_SLOT3},
    {.slot = 4,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 4",
     .detail = "SLOT4_PCI1",
     .fill_order = 3,
     .bus = TNT_PCI_BUS_2,
     .device = 14,
     .int_line = ANS_INT_SLOT4},
    {.slot = 5,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 5",
     .detail = "SLOT5_PCI1",
     .fill_order = 2,
     .bus = TNT_PCI_BUS_2,
     .device = 15,
     .int_line = ANS_INT_SLOT5},
    {.slot = 6,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 6",
     .detail = "SLOT6_PCI1",
     .fill_order = 1,
     .bus = TNT_PCI_BUS_2,
     .device = 16,
     .int_line = ANS_INT_SLOT6},
    // The three soldered-down PCI devices, all on Bandit 1 (Apple, ibid.,
    // §4.6.2 — the six-device bus).  Grand Central's own config presence at
    // IDSEL 16 is attached by grand_central.c, not from this table, exactly
    // as on the Macintosh boards.
    //
    // The 54M30 takes NO interrupt line: "the 54M30 does not have an
    // interrupt" (ibid., §4.2), and allocating it a Grand Central external
    // would corrupt the map.  The two 53C825As take EXT2 and EXT6, the two
    // positions the Network Server freed by ganging both Bandits' error
    // interrupts onto EXT1.
    {.slot = 7,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Built-in video",
     .detail = "VIDEO",
     .bus = TNT_PCI_BUS_1,
     .device = 15,
     .int_line = 0,
     .builtin_card_id = "cirrus_54m30",
     .function = "display", // soldered to Bandit 1: its `display`
     .function_index = -1},
    // The two 53C825As are SCSI controllers soldered to Bandit 1: by their
    // role's name under it, `scsi[0]` and `scsi[1]` in device order, each
    // with its bus.
    {.slot = 8,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 0)",
     .detail = "FWSCSI0",
     .bus = TNT_PCI_BUS_1,
     .device = 17,
     .int_line = ANS_INT_FW0,
     .builtin_card_id = "sym53c825_0",
     .function = "scsi",
     .function_index = 0},
    {.slot = 9,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 1)",
     .detail = "FWSCSI1",
     .bus = TNT_PCI_BUS_1,
     .device = 18,
     .int_line = ANS_INT_FW1,
     .builtin_card_id = "sym53c825_1",
     .function = "scsi",
     .function_index = 1},
    {0},
};

// ============================================================
// The 500
// ============================================================

// Bays 4-6 cable to the SECOND fast/wide controller, which the production
// ROM's own device aliases settle: `disk0`..`disk3` resolve through
// `/bandit/53c825@11`, `disk4` onward through `@12`.  That controller is
// live -- channel 1, pci_bridge[0].scsi[1], drives its own bus, and
// ans-scsi drives a CD-ROM on it through Open Firmware's probe-scsi2.
//
// ID 0 on the second controller is not a bay but a free address on the 500
// (the 700 has a rear bracket there).  It is where a Windows NT installation
// lives: powermac-nt-hal's `bootdisk.of` hands Open Firmware
// `/bandit/53c825@12/sd@0,0` as the boot path, and the CD the install reads
// from holds ID 0 on the FIRST controller, so the two cannot share.  The
// startup record cannot name this bus, so a disk here is started up from
// through bootdisk.of, not through the record.
static const storage_bay_decl_t ans500_bays_bus1[] = {
    {.unit = 4, .label = "Front bay 4"},
    {.unit = 5, .label = "Front bay 5"},
    {.unit = 6, .label = "Front bay 6"},
    {0},
};

static const storage_bus_decl_t ans500_storage[] = {
    ANS_STORAGE_BUS0,
    ANS_STORAGE_BUS1(ans500_bays_bus1),
    {0},
};

static const tnt_board_desc_t ans500_board = {
    // BoxID straps.  The 9500 bits stand ("bits not mentioned are the same
    // as in 9500"), and the ANS adds a top byte whose only CONSTANT member
    // is the hardwired box identifier BoxId0 = 1 / BoxId1 = 0 (LE bits 11
    // and 12).  Bit 14 is NOT the Macintosh boards' "MESH present" strap
    // here — it is `Keyswitch LockedL` — and bit 15 is `TwoSuppliesH`, so
    // neither of the 9500's idle-high straps applies.  The keyswitch and
    // PSU bits are live state, contributed at read time by gbus.c.
    //
    // Bit 8 idles HIGH on this board.  POST reads Board Register 1
    // byte-reversed (`lwbrx`) on every boot whose store already carries
    // its "RobG" signature, and `andi. r6,r6,0x100` decides: bit 8 clear
    // sends it into the ROM's serial diagnostic monitor (`>` on ttya,
    // T/A/Q commands, no timeout) instead of Open Firmware.  A Network
    // Server that boots is a Network Server whose bit 8 reads set.
    // (ANS_BOARD_COMMON: BoxId0 = 1, BoxId1 = 0, bit 8 high.)  The ANS ROM is
    // built from the 9500 v2 codebase and takes the 9500 arm of Hammerhead's
    // +$20 selector (bit 30 SET); machine identity proper comes from the
    // 53C825A probe that sets `?esb`, not from here.
    ANS_BOARD_COMMON,
    // "The system clock is provided by the CPU card" and 40-50 MHz is
    // supported (ibid., §6).  The 700/150's 50 MHz is ATTESTED — the
    // machine prints "150 MHz 604, 50 MHz Bus" on its own LCD.  The
    // 500/132's 44 MHz is DERIVED from the fast-L2 rule ("Network Server
    // ROM enables 'fast L2' mode for bus speeds of 44 MHz or less") and
    // the 3:1 ratio the 132 MHz card implies; treat it as a fitted
    // constant until the ladder shows which path the ROM takes.
    .bus_hz = 44000000u,
    // Deltas: #4 MESH gone (two 53C825As), #6/#9 the GBUS island (LCD,
    // board registers, Ethernet PROM), #7 parity DRAM (60 ns timing); no
    // video bus -- Apple's map marks the Bandit 0 slice not implemented.
    .l2_kb = 512u, // 512 KB cache DIMM (8500-compatible slot)
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t ans500_roms[] = {
    {"49b2be8f-5f2aeeb25507b2cb", 0}, // Apple Network Server 500/700 ROM (2.0 prototype, Mac OS)
    {"962f6c13-50348b3d0126096b", 0}, // Apple Network Server 500/700 ROM (Open Firmware 2.26NT, Windows NT)
    {"962f6c13-c60da96de537f08a", 0}, // Apple Network Server 500/700 ROM (Open Firmware 1.1.20.1)
    {"962f6c13-d540b3dd5bcf9caa", 0}, // Apple Network Server 500/700 ROM (Open Firmware 1.1.22)
    {"9630c68b-a71fb907dd180b8a", 0}, // Apple Network Server 500/700 ROM (Open Firmware 2.26B6)
    {NULL,                        0},
};

const hw_profile_t machine_ans500 = {
    .name = "Apple Network Server 500",
    .id = "ans500",
    .roms = ans500_roms,
    .menu_family = "Servers",
    .menu_order = 3,
    .freq = 132000000, // 132 MHz 604 processor card
    .ram_default = 0x2000000, // 32 MB, as shipped
    // Eight DIMM slots in four interleaved bank pairs, 512 MB the ROM's
    // decode ceiling, not the chipset's (ans_ram_options_kb, above)
    ANS_PROFILE_COMMON,
    .storage = ans500_storage,
    .options = ans500_options,
    .board = &ans500_board,
};
