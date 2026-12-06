// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// q900.c
// Macintosh Quadra 900 ("Eclipse", 25 MHz 68040, October 1991) — the tower
// member of the MCU/DAFB family.  Shares the 420DBFF3 ROM with the Quadra 700;
// the ROM picks the tower paths from the VIA1 PA model sense (PA & $56 == $50)
// and the box's ProductInfo flags (UniversalTables.a InfoQuadra900):
//   * ClockEgret + Caboose — RTC/PRAM/power/keyswitch behind an
//     Egret-protocol system manager on VIA1's SR + PB3/PB4/PB5 handshake
//     (the "Caboose" firmware is Egret-compatible)
//   * ADBIop — ADB behind the SWIM/ADB IOP (like the IIfx), NOT Caboose
//   * SCC and SWIM behind two Apple PIC/IOPs at island $C000 / $1E000
//     (host register layout identical to the IIfx PIC)
//   * two NCR 53C96 SCSI buses: internal at $F000/$F100, external at
//     $F402/$F502 (OrwellDecoderTable); INTs wire-OR onto VIA2 CB2
//   * five NuBus '90 slots A-E on VIA2 PA1-PA5

#include "machine_checkpoint.h"
#include "mcu.h"
#include "q900_internal.h"

#include "mac_host_io.h"
#include "machine.h"
#include "slot_tables.h"
#include "system_internal.h"

#include "adb.h"
#include "asc.h"
#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "cpu.h"
#include "cpu_internal.h" // cpu->mmu — the CPU-owned 040 MMU register file
#include "dafb.h"
#include "egret.h"
#include "floppy.h"
#include "image.h"
#include "iop.h"
#include "log.h"
#include "memory.h"
#include "mmu.h"
#include "mmu040.h"
#include "nubus.h"
#include "pram_defaults.h"
#include "rom.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "sonic.h"
#include "via.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// ============================================================
// VIA callbacks (tower wiring: Caboose on VIA1, IOP IRQs on VIA2)
// ============================================================

// VIA1 outputs: PB carries the Egret/Caboose handshake (PB4 viaFull, PB5
// sysSes; PB3 xcvrSes is our input to the host) — VIA1InitQuadra900.  Port A
// is all model-sense inputs on the tower (no head select: floppy is behind
// the SWIM IOP).
void q900_via1_output(void *context, uint8_t port, uint8_t output) {
    egret_via1_port_output(mcu_st((config_t *)context)->caboose, port, output);
}

// VIA1 SR shift-out: a command byte for Caboose (Egret byte pump).
void q900_via1_shift_out(void *context, uint8_t byte) {
    egret_via1_shift_input(mcu_st((config_t *)context)->caboose, byte);
}

// VIA2 outputs: PB3/PB6 select the sound input source on the towers; DFAC
// programming itself lives behind Caboose (WrDFAC, accept-and-log there).
// Nothing the model consumes (quadra040_via2_output).  The EASC interrupt is
// quadra040's (VIA2 CB1).

// The two 53C96 INT outputs wire-OR (active-low) onto VIA2 CB2:
// don't drop the line while the other controller still requests.
static void q900_scsi_irq_update(config_t *cfg, int bit, bool active) {
    mcu_state_t *st = mcu_st(cfg);
    st->scsi_irq_or = active ? (st->scsi_irq_or | (uint8_t)(1u << bit)) : (st->scsi_irq_or & (uint8_t) ~(1u << bit));
    via_input_c(st->q.core.via2, 1, 1, st->scsi_irq_or ? 0 : 1);
}

void q900_scsi96_irq(void *context, bool active) {
    q900_scsi_irq_update((config_t *)context, 0, active);
}

static void q900_scsi96_ext_irq(void *context, bool active) {
    q900_scsi_irq_update((config_t *)context, 1, active);
}

// Level-4 source: the SCC chip INT (bypass-mode servicing) ORs with the SCC
// IOP host INT (mailbox traffic) — same combination the IIfx routes into its
// OSS source.
static void q900_scc_irq_update(config_t *cfg, int bit, bool active) {
    mcu_state_t *st = mcu_st(cfg);
    st->scc_irq_or = active ? (st->scc_irq_or | (uint8_t)(1u << bit)) : (st->scc_irq_or & (uint8_t) ~(1u << bit));
    m68k_board_update_ipl(cfg, M68K_BOARD_IRQ_SCC, st->scc_irq_or != 0);
}

void q900_scc_irq(void *context, bool active) {
    q900_scc_irq_update((config_t *)context, 0, active);
}

static void q900_scc_iop_irq(void *context, bool active) {
    q900_scc_irq_update((config_t *)context, 1, active);
}

// SWIM/ADB IOP host INT → VIA2 CA2 (level 2; VIA2InitQuadra900
// PCR "CA2 ind input neg active edge (SWIM IOP)").
static void q900_swim_iop_irq(void *context, bool active) {
    via_input_c(mcu_st((config_t *)context)->q.core.via2, 0, 1, active ? 0 : 1);
}

// ============================================================
// Board hooks (mcu_board_t)
// ============================================================

// Model sense on VIA1 PA: the ROM's identify table matches PA & $56 == $50
// for the Q900 (InfoQuadra900: PA6=1, PA4=1, PA2=0, PA1=0).  PA7 idles high
// (board default), PA0 is the diagnostic-mode strap and must idle HIGH for a
// normal boot (same as the Q700).  The shared lines idle (VIA1 CA1 the 60 Hz
// tick reference, VIA2 PA the Ethernet/slot/video requests, CA1 /SLOTIRQ,
// CB1 sound); the tower adds VIA1 CA2, the keyswitch "secure" sense (high =
// not secure), and VIA2 CA2 (SWIM IOP host INT) and CB2 (SCSI INT).
void q900_straps(config_t *cfg) {
    const mcu_board_t *board = (const mcu_board_t *)cfg->machine->board;
    via_t *via1 = mcu_st(cfg)->q.core.via1, *via2 = mcu_st(cfg)->q.core.via2;
    quadra040_idle_lines(cfg, board->desc->via1_pa_model | 1u);
    via_input_c(via1, 0, 1, 1);
    via_input_c(via2, 0, 1, 1);
    via_input_c(via2, 1, 1, 1);
    // VIA2 PB keyswitch/power/speed senses (HardwarePrivateEqu.a): PB0
    // keyswitch shadow (0 = SECURE) idles ON, PB1 bus unlocked, PB2 soft
    // power (0 = off) idles ON, PB5 CPU speed sense (0 = 25 MHz).
    via_input(via2, 1, 0, 1);
    via_input(via2, 1, 1, 1);
    via_input(via2, 1, 2, 1);
    via_input(via2, 1, 5, cfg->machine->freq >= 33000000 ? 1 : 0);
}

// The tower's own connections: the external 53C96's INT onto the VIA2 CB2
// wire-OR; Caboose on VIA1's SR and PB handshake, keeping the RTC/PRAM; the
// IOPs' host INTs and the chips behind their bypass windows.
void q900_wire(config_t *cfg) {
    mcu_state_t *st = mcu_st(cfg);
    line_connect(scsi_53c96_irq_line(st->scsi96_ext), q900_scsi96_ext_irq, cfg, NULL);
    egret_connect(st->caboose, st->q.core.via1, st->q.core.rtc);
    iop_set_irq(st->scc_iop, q900_scc_iop_irq, cfg);
    iop_set_bypass_port(st->scc_iop, &scc_reg_port, st->q.core.scc);
    iop_set_irq(st->swim_iop, q900_swim_iop_irq, cfg);
    iop_set_bypass_port(st->swim_iop, &floppy_reg_port, st->q.floppy);
}

// ============================================================
// Machine descriptor
// ============================================================

// Four banks of four equal 30-pin SIMMs (1, 4 or 16 MB each), every bank on
// its own 64 MB decode window: the totals up to 64 MB Apple documents at
// launch, then 128 / 192 / 256 MB with 16 MB SIMMs.  The ceiling is the
// board's (sixteen 16 MB SIMMs), not the launch-era 64 MB figure, and the
// Q950 shares it -- same Eclipse board (#184).
const uint32_t q900_ram_options_kb[] = {4096,  8192,  12288, 16384, 20480,  24576,  28672,  32768, 36864,
                                        40960, 49152, 53248, 65536, 131072, 196608, 262144, 0};

// The towers' two 53C96 buses: the internal cable (the hard disk bay and the
// lower front bay, where the CD-ROM drive goes) and the external chain
// (machine.scsi2), one SCSI ID space between them.  The startup record names
// a SCSI ID alone, so only the internal bus can hold the startup device.
static const storage_bay_decl_t q900_internal_bays[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {.unit = 3, .label = "Lower front bay"},
    {0},
};

const storage_bus_decl_t q900_storage[] = {
    {.id = "scsi",
     .path = "machine.scsi[0].bus",
     .label = "Internal SCSI",
     .kind = STORAGE_KIND_SCSI,
     .media_bus = MEDIA_BUS_SCSI,
     .units = MAC_SCSI_UNITS,
     .reserved = MAC_SCSI_RESERVED,
     .shares_units_with = "scsi2",
     .bays = q900_internal_bays,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true},
    {.id = "scsi2",
     .path = "machine.scsi[1].bus",
     .label = "External SCSI",
     .kind = STORAGE_KIND_SCSI,
     .media_bus = MEDIA_BUS_SCSI2,
     .units = MAC_SCSI_UNITS,
     .reserved = MAC_SCSI_RESERVED,
     .shares_units_with = "scsi",
     .external_connector = true,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD},
    {0},
};

// NuBus topology: five NuBus '90 sockets A-E; the 040 PDS is
// mechanically aligned with slot E.  Built-in DAFB video is pseudo-slot 9.
// The tower's five NuBus '90 sockets $A-$E, shared with the Q950: same
// Eclipse board, and Apple says five for both -- "expansion opportunities are
// provided by five NuBus slots and one processor-direct slot" (Quadra 900
// Developer Note) and "five NuBus expansion slots with NuBus '90 features"
// (Quadra 950 Developer Note).  The Q700 keeps its own two-socket table: its
// note says "two NuBus slots and one processor-direct slot".
const nubus_slot_decl_t q900_nubus_slots[] = {
    {.slot = 0xA, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot A", .fill_order = 1},
    {.slot = 0xB, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot B", .fill_order = 2},
    {.slot = 0xC, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot C", .fill_order = 3},
    {.slot = 0xD, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot D", .fill_order = 4},
    {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot E", .fill_order = 5},
    {0},
};

static const mcu_board_desc_t q900_board_desc = {
    .common = MCU_BOARD_COMMON(mcu_q900_io_ranges),
    .ram_bank_count = 4, // sixteen SIMM sockets = four four-SIMM banks
    .via1_pa_model = 0xD0, // Q900 model sense: PA & $56 == $50 (InfoQuadra900)
    .dafb_vram_size = 0x00200000u, // modelled maxed; ships 1 MiB, expands to 2
};

static const mcu_board_t q900_board = {
    .desc = &q900_board_desc,
    .via1_output = q900_via1_output,
    .via1_shift_out = q900_via1_shift_out,
    .via2_output = quadra040_via2_output,
    .tower = true,
    .straps = q900_straps,
    .wire = q900_wire,
    .scc_irq = q900_scc_irq, // SCC chip INT ORs with the SCC IOP host INT
    .scsi96_irq = q900_scsi96_irq, // both 53C96 INTs wire-OR onto VIA2 CB2
};

const hw_profile_t machine_q900 = {
    .name = "Macintosh Quadra 900",
    .id = "q900",

    .cpu_model = 68040,
    .freq = 25000000, // 25 MHz
    .mmu_kind = MMU_68040,

    .address_bits = 32,
    .ram_default = 0x1000000, // 16 MB (a typical well-equipped machine)
    .ram_max = 0x10000000, // 256 MB (sixteen 16 MB SIMMs, four 4-SIMM banks)
    .rom_size = 0x100000, // 1 MB (shared 420DBFF3 image)

    .ram_options = q900_ram_options_kb,
    .floppy_slots = mac_floppy_slots_1hd,
    .storage = q900_storage,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .builtin_video = &mcu_builtin_video_q900,
    .cdrom_drive = &scsi_cd_drive_applecd_sc_plus,

    .nubus_slots = q900_nubus_slots,

    .pram = &pram_defaults_iifx,
    .substrate = &mcu_substrate,
    .board = &q900_board,
};
