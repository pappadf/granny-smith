// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ans700.c
// Apple Network Server 700/150 ("Shiner HE", February 1996) — the larger of
// the two Network Servers.  150 MHz MPC604 on a 50 MHz processor bus, 1 MB
// L2 cache DIMM, 48 MB of parity DRAM, six PCI slots, seven front SCSI bays
// plus two rear ones, and one or two hot-swap 425 W supplies.
//
// See ans500.c for the board itself; everything structural is shared.
// Apple's own framing of the split (Apple, "Network Server Hardware
// Developer Notes", 1996, §1.1.2): the two models are "distinguished by:
// More drive Bays; Redundant Power Supplies; Higher Clock frequency; More
// Cache memory."  Its service documentation calls them LE (= 500) and HE
// (= 700) and budgets "180 watts for the LE, 260 watts for the HE."
//
// Almost nothing here is visible to an emulator: same board, same ASICs,
// same slots, same two 53C825A controllers.  The register-level deltas are
// exactly three — the CPU card's clock (which the family turns into the
// decrementer tick rate AND the fast-L2 decision), the L2 DIMM size
// Hammerhead +$E0 reports, and `TwoSuppliesH` in Board Register 1.  Both
// profiles exist because AIX and the service documentation distinguish
// them, and every ladder row runs BOTH, because two machines that barely
// differ are exactly where a bug hides in the one nobody tested.
//
// The 700/150's bus speed is the one clock figure Apple ever prints, and it
// prints it on the machine's own front-panel LCD: `150 MHz 604, 50 MHz Bus`
// ("Setting Up the Network Server", p. 86).  At 50 MHz the ROM does NOT
// enable fast L2 — that mode is for "bus speeds of 44 MHz or less" — which
// is the one place the 500 is architecturally ahead of the 700.

#include "slot_tables.h"
#include "tnt.h"

// The 700 takes a second, redundant power supply; it shipped with one.
static const config_value_decl_t ans_psu_values[] = {
    {.id = "one", .label = "One"},
    {.id = "two", .label = "Two"},
    {.id = NULL},
};

const config_option_decl_t ans700_options[] = {
    {.id = "power_supplies", .label = "Power supplies", .values = ans_psu_values, .default_value = "one"},
    ANS_KEYSWITCH_OPTION,
    {.id = NULL},
};

// Bus 1 carries the same front bays 4-6 as the 500, PLUS the two rear bays
// this model adds -- which is how Apple's count works out: "The buses
// accommodate four, five, and seven SCSI devices, respectively."  Four on
// bus 0 (the CD bay plus bays 1-3), five on bus 1 (front 4-6 plus the two
// rear).  Until this the table was byte-identical to the 500's while the
// comment above described a topology it did not express.
static const storage_bay_decl_t ans700_bays_bus1[] = {
    {.unit = 4, .label = "Front bay 4"},
    {.unit = 5, .label = "Front bay 5"},
    {.unit = 6, .label = "Front bay 6"},
    {.unit = 0, .label = "Rear bracket, top"},
    {.unit = 1, .label = "Rear bracket, bottom"},
    {0},
};

static const storage_bus_decl_t ans700_storage[] = {
    ANS_STORAGE_BUS0,
    ANS_STORAGE_BUS1(ans700_bays_bus1),
    {0},
};

static const tnt_board_desc_t ans700_board = {
    ANS_BOARD_COMMON, // (ans500.c)
    .bus_hz = 50000000u, // ATTESTED: the machine prints "50 MHz Bus" itself
    .l2_kb = 1024u, // 1 MB cache DIMM
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t ans700_roms[] = {
    {"49b2be8f-5f2aeeb25507b2cb", 1}, // Apple Network Server 500/700 ROM (2.0 prototype, Mac OS)
    {"962f6c13-50348b3d0126096b", 1}, // Apple Network Server 500/700 ROM (Open Firmware 2.26NT, Windows NT)
    {"962f6c13-c60da96de537f08a", 1}, // Apple Network Server 500/700 ROM (Open Firmware 1.1.20.1)
    {"962f6c13-d540b3dd5bcf9caa", 1}, // Apple Network Server 500/700 ROM (Open Firmware 1.1.22)
    {"9630c68b-a71fb907dd180b8a", 1}, // Apple Network Server 500/700 ROM (Open Firmware 2.26B6)
    {NULL,                        0},
};

const hw_profile_t machine_ans700 = {
    .name = "Apple Network Server 700",
    .id = "ans700",
    .roms = ans700_roms,
    .menu_family = "Servers",
    .menu_order = 4,
    .freq = 150000000, // 150 MHz 604 processor card
    .ram_default = 0x3000000, // 48 MB, as shipped
    ANS_PROFILE_COMMON,
    .storage = ans700_storage,
    .options = ans700_options,
    .board = &ans700_board,
};
