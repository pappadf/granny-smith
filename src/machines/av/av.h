// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// av.h
// The Cyclone/Tempest AV family (Quadra 840AV / Centris 660AV): the 68040 +
// YMCA + PSC + CIVIC/Sebastian + Cuda generation.
// Chip-named like mcu/, mdu/, oss/ — YMCA is the memory controller that
// defines the generation, but the family is best known by its "AV" branding.
//
// Traits this family implements:
//   * access-triggered ROM-at-zero overlay: the 2 MB boot ROM is readable at
//     $00000000 out of reset; the FIRST access to the ROM aperture
//     ($40800000-$40A00000) restores RAM at zero.  There is no software
//     overlay-disable on this platform (YMCA_EPROMmode is never written;
//     vOverlay does not exist).
//   * YMCA register file at $50F30400: 1-bit registers accessed as longwords
//     with the value in bit 31; machine-ID straps at +$38..$44,
//     speed/width latches, and the per-bank boundary/size shift registers
//     that drive RAM bank mapping.
//   * CPU-ID register $5FFFFFFC reading $A55A2830, not writable.
//   * the I/O island at $50F00000-$50F3FFFF with its non-serialized alias at
//     $50F40000 (mirror mask $3FFFF), run on the shared board_io engine.
//   * MUNI NuBus bridge latches; a 660AV without the NuBus adapter must
//     bus-error on MUNI_Control so the ROM's TestForMUNI clears MUNIExists.
//   * interrupts: VIA1→1, PSC-VIA2 window→2, MACE→3, PSC-L4→4, PSC-L5→5,
//     PSC-L6→6, NMI→7 (routed, but nothing asserts it: no programmer's
//     switch is modelled), resolved through
//     machine_irq_update with the family's own routing table.
//   * NO VIA2 chip, no ASC, no SWIM, no SONIC, no IOPs — the PSC replaces
//     them all (config_t.via2 stays NULL; the IPL-2 path is the PSC's
//     VIA2 window).

#ifndef GS_MACHINES_AV_H
#define GS_MACHINES_AV_H

#include "checkpoint.h"
#include "cpuid_page.h"
#include "m68k_board.h" // shared core builder + IRQ resolver + fill_page
#include "m68k_board_io.h" // the shared I/O dispatch engine, board-descriptor face
#include "m68k_board_overlay.h"
#include "memory.h"
#include "ram_banks.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct adb;
struct floppy;
struct scsi;
struct av_civic;
struct cuda;
struct av_dsp;
struct av_enet;
struct av_new_age;
struct av_psc;
struct av_singer;
struct av_vdc;
struct mmu_state;
struct nubus_slot_decl;
struct scsi_53c96;

// YMCA register file ($50F30400): every register is 1 bit wide,
// accessed as a longword with the value in bit 31.  The file spans offsets
// $000-$197 (bank 7's last size bit at $18C, then Test_Mode/Refresh_Test).
#define AV_YMCA_REG_COUNT (0x198 / 4)

// Machine-ID strap registers (CPUID0..3 at $38/$3C/$40/$44; nibble bit n =
// strap register n's bit 31 — Tempest25 %1011 = $B, Cyclone40 %1111 = $F).
#define AV_YMCA_CPUID0 (0x38 / 4)

// Per-bank register blocks: bank n at $50 + n*$28; 7 boundary bits (A20-A26)
// then 3 size bits (Sz0-Sz2), one register (= one longword) per bit.
#define AV_YMCA_BANK_BASE   0x50
#define AV_YMCA_BANK_STRIDE 0x28
#define AV_YMCA_BANK_COUNT  8
#define AV_YMCA_BDRY_BITS   7
#define AV_YMCA_SIZE_BITS   3

// MUNI register block ($50F30000): only two registers are used by
// the boot ROM — IntCntrl (+$00, written) and Control (+$08, read/written).
#define AV_MUNI_INTCNTRL  0x00
#define AV_MUNI_CONTROL   0x08
#define AV_MUNI_BLKATTMPT 0x0C // block-attempt enables: written bit n = slot n+1, read back bit n = slot n

// IRQ source bits driven into the interrupt router (one per 68k IPL).
#define AV_IRQ_VIA1 (1 << 0) // IPL 1: VIA1 (60 Hz tick, Cuda SR, one-second)
#define AV_IRQ_VIA2 (1 << 1) // IPL 2: PSC VIA2 window (SCSI, FDC, slots, VBL)
#define AV_IRQ_L3   (1 << 2) // IPL 3: MACE
#define AV_IRQ_L4   (1 << 3) // IPL 4: SCC / Singer / DMA-complete
#define AV_IRQ_L5   (1 << 4) // IPL 5: DSP
#define AV_IRQ_L6   (1 << 5) // IPL 6: 60.15 Hz
#define AV_IRQ_NMI  (1 << 6) // IPL 7: NMI switch

// The AV-family board descriptor: per-machine hardware data consumed by the
// shared family (parallel to mcu_board_desc_t).
typedef struct av_board_desc {
    // The eight fields the shared 68k code reads -- see m68k_board_desc_t.
    // Embedded, not repeated: one definition, one place to document it.
    m68k_board_desc_t common;
    uint8_t strap_nibble; // YMCA machine-ID straps ($F 840AV, $B 660AV)
    bool muni_present; // false → the MUNI window bus-errors (a 660AV without its NuBus adapter)
    // The memory the board carries: RAM soldered on as YMCA bank 0 (0 =
    // none), and its 72-pin SIMM slots, slot k wired to banks
    // simm_first_bank + 2k and + 2k + 1.
    uint32_t ram_onboard;
    uint8_t simm_slots;
    uint8_t simm_first_bank;
    // Bus clocks of a single DRAM read by the main processor, which a read of
    // a cache-inhibited page costs (840AV/660AV Developer Note, Table 2-3).
    // The RTM's DSP boot handshake polls such a page in a counted loop; see
    // docs/internals/machines/av/dsp.md.
    uint8_t uncached_read_cycles;
    // The VRAM fitted (CIVIC's frame buffer): 1 MB on the 660AV, which cannot
    // take 2 MB (its developer note), 2 MB on the 840AV (civic.h).
    uint32_t vram_size;
} av_board_desc_t;

// The .common block both AV boards share: YMCA+PSC, the 2 MB ROM window at
// $40800000, the 256 KiB I/O island (+ the $50F40000 alias), super-slots
// and slots bus-erroring from $A0000000 (see nubus.h).
#define AV_BOARD_COMMON                                                                                                \
    {                                                                                                                  \
        .chipset = "YMCA+PSC",                                                                                         \
        .rom_base = 0x40800000u,                                                                                       \
        .rom_end = 0x40A00000u,                                                                                        \
        .io_ranges = av_io_ranges,                                                                                     \
        .io_mirror_mask = 0x0003FFFFu,                                                                                 \
        .io_unmapped_read = 0xFF,                                                                                      \
        .bus_err_lo = 0xA0000000u,                                                                                     \
        .bus_err_hi = NUBUS_BERR_HI,                                                                                   \
    }

// Decompose `ram` bytes into the board's YMCA banks: the soldered bank,
// then SIMMs of 4/8/16/32 MB (32 MB = two 16 MB banks), the largest that
// fit first.  False when the total is no SIMM population of this board.
bool av_ram_banks(const av_board_desc_t *desc, uint32_t ram, uint32_t size[AV_YMCA_BANK_COUNT]);

// Per-machine hooks + data, named by hw_profile_t.board.
typedef struct av_board {
    const av_board_desc_t *desc;
} av_board_t;

// The AV board's state (machine.board, class av_board): the YMCA and MUNI
// register files and the bank map they drive, the ROM overlay, the I/O
// island and the CPU-ID page -- and the board's concrete pointers to the
// peers it decodes and wires (Connections), which the family's connect sets.
typedef struct av_board_state {
    config_t *cfg; // the machine's infrastructure: memory map, scheduler, CPU (log PCs)
    sched_event_t ev_scsi_pump; // its event types (scheduler handles)
    const av_board_desc_t *desc; // the profile's board
    // Peers (the family's connect)
    m68k_core_t core;
    struct scsi *scsi;
    struct cuda *cuda; // behavioral Cuda 2.37 model on VIA1's SR
    struct av_psc *psc; // DMA + interrupt controller (the platform's heart)
    struct av_civic *civic; // CIVIC frame buffer + Sebastian RAMDAC
    struct av_new_age *fdc; // New Age floppy controller (machine.floppy.fdc; the drive is floppy)
    struct av_enet *enet; // built-in Ethernet: MACE + PSC channels 1/2 (enet.c)
    struct scsi_53c96 *scsi96; // NCR 53C96 inside Curio

    m68k_board_overlay_t overlay; // ROM-at-zero until the aperture is touched
    board_io_t io; // device handles for the shared I/O engine
    uint8_t ymca_regs[AV_YMCA_REG_COUNT];
    uint32_t bank_size[AV_YMCA_BANK_COUNT]; // installed bytes (0 = empty)
    uint32_t bank_image_off[AV_YMCA_BANK_COUNT]; // offset in the flat RAM image
    ram_banks_t ram; // the YMCA's RAM decode claim (ram_banks.h)
    uint32_t muni_intcntrl;
    uint32_t muni_control;
    uint32_t muni_blkattmpt; // as written (bit n = slot n+1)
    memory_interface_t io_interface; // registered at the $50F00000 island
    cpuid_page_t cpuid; // $5FFFFFFC CPU-ID register page
} av_board_state_t;

// The AV family; q840av/q660av build with it.
extern const struct object_build_ops av_family;
// CIVIC built-in video as a display device (840AV, 660AV).
extern const builtin_video_desc_t av_builtin_video_q840av;
extern const builtin_video_desc_t av_builtin_video_q660av;

// AV I/O window table (exposed for the address-map unit test).
extern const board_io_range_t av_io_ranges[];

// Set/clear an IRQ source bit and re-derive the CPU IPL through the family
// routing table (highest active source wins).
void av_update_ipl(config_t *cfg, int source, bool active);

// The AV family's IRQ routing table (sentinel-terminated; for unit tests).
const machine_irq_route_t *av_irq_routes(void);

// The New Age floppy controller's AV face (new_age.c): the shared chip
// model (core/peripherals/new_age.h) decoded at $50F2A000 — $101 = STR read
// / DRR write, $141 = the data register — with its DMA on PSC channel 3 and
// its INT a level into PSC-VIA2 bit 5.
typedef struct av_new_age av_new_age_t;
av_new_age_t *av_new_age_init(config_t *cfg);
// Load a saved FDC over one as built (av_new_age_checkpoint's block).
void av_new_age_load(av_new_age_t *fdc, checkpoint_t *cp);
void av_new_age_delete(av_new_age_t *fdc);
void av_new_age_checkpoint(av_new_age_t *fdc, checkpoint_t *cp);
void av_new_age_reset(av_new_age_t *fdc); // the board's /RESET net
// Connect the controller to the drive it runs and to the PSC its DMA channel
// and interrupt are on (the board's connect).
struct floppy;
struct av_psc;
void av_new_age_attach(av_new_age_t *fdc, struct floppy *drive, struct av_psc *psc);
// The FDC as the build engine makes it (machine_build.h): machine.floppy.fdc.
extern const class_desc_t av_new_age_class;
// Its register port, the register the window offset; an inspection does not
// pop the result FIFO.
extern const reg_port8_t av_new_age_port;

// Wake the PSC SCSI bus-master pump.  It stops re-arming itself when the
// channel goes idle, so the guest programming that channel (psc.c) starts it
// again.  Their context is the board.
void av_scsi_pump_arm(void *board, uint32_t chan); // av_psc_scsi_touch's receiver
void av_scc_dma_arm(void *board, uint32_t chan); // av_psc_scc_touch's receiver

#endif // GS_MACHINES_AV_H
