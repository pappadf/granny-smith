// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// quadra040.h
// The device block and board plumbing every 68040 Quadra substrate built
// around the Quadra 700's parts shares: the MCU family (Quadra 700/900/950,
// mcu.h) and the MEMC family (Centris/Quadra 610/650/800 and the MEMCjr
// boards, memc/memc.h).  Both carry the same 53C96, SONIC and MAC
// PROM, EASC, SWIM, DAFB-compatible video and YANCC-compatible NuBus
// controller on the same 256 KiB I/O island, the same ROM-at-zero trip-wire
// and the same /SLOTIRQ aggregate on VIA2 port A; what defines each family
// is its memory controller.
//
// Each family's machine state embeds a quadra040_t as its FIRST member, so
// quadra040_st() reaches it from cfg->machine_context whichever family is
// running: the typed pointers to the devices every 040 board shares, which
// the build engine makes (quadra040_children), and the board's own decode
// state.  The island handler rows and IRQ callbacks below serve both.

#ifndef GS_MACHINES_MCU_QUADRA040_H
#define GS_MACHINES_MCU_QUADRA040_H

#include "checkpoint.h"
#include "m68k_board.h"
#include "m68k_board_io.h"
#include "m68k_board_overlay.h"
#include "memory.h"
#include "system_internal.h"
#include "yancc.h"

#include <stdbool.h>
#include <stdint.h>

struct adb;
struct asc;
struct dafb;
struct mmu_state;
struct scsi_53c96;
struct sonic;
struct scsi;
struct floppy;

// The .common block of a 68040 Quadra board: the 256 MB ROM window at
// $40000000 (the 1 MB ROM mirrors through it), the 256 KiB I/O island whose
// undecoded reads float high (see m68k_board.h), and slots $1-$8 and the
// standard slot space below the built-in video bus-erroring.  Only the
// chipset name and the island's decode table differ between boards.
#define M68K040_BOARD_COMMON(chipset_, io_ranges_)                                                                     \
    {                                                                                                                  \
        .chipset = (chipset_),                                                                                         \
        .rom_base = 0x40000000u,                                                                                       \
        .rom_end = 0x50000000u,                                                                                        \
        .io_ranges = (io_ranges_),                                                                                     \
        .io_mirror_mask = 0x0003FFFFu,                                                                                 \
        .io_unmapped_read = 0xFF,                                                                                      \
        .bus_err_lo = 0xF1000000u,                                                                                     \
        .bus_err_hi = NUBUS_BERR_HI,                                                                                   \
    }

// The shared device block: the first member of mcu_state_t and
// memc_state_t.
typedef struct quadra040 {
    const m68k_board_desc_t *common; // the board's ROM window and island table
    // Typed pointers to the machine's devices (machine_build.h): the 68k core
    // with both VIAs, the internal SCSI bus (its 53C96 is scsi96), the SWIM,
    // the VIA ADB transceiver, the EASC, the video, the SONIC and the bridge.
    m68k_core_t core;
    struct scsi *scsi;
    struct floppy *floppy;
    struct adb *adb; // the VIA-driven ADB transceiver; NULL where an IOP or Egret has the bus
    struct asc *asc; // EASC (ASC-compatible core)
    struct dafb *dafb; // DAFB(-compatible) built-in video
    struct scsi_53c96 *scsi96; // the (first) NCR 53C96
    struct sonic *sonic; // DP83932 SONIC Ethernet (no wire); NULL on a board without one
    uint8_t sonic_byte2; // high byte latched from an in-flight SONIC register write
    const uint8_t *mac_prom; // the Ethernet MAC-address PROM's eight bytes
    // /SLOTIRQ aggregate: bit n set = the VIA2 PA n source is asserting
    // (Ethernet 0, NuBus $A-$E 1-5, built-in video 6).  CA1 follows the OR.
    uint8_t slot_pa_mask;
    yancc_t *yancc; // the YANCC / Kiwi NuBus bridge (machine.board.nubus_bridge)
    m68k_board_overlay_t overlay; // ROM-at-zero until the aperture is touched
    struct mmu_state *bus_mmu; // bus-side resolver; the 040 walker's registers live on the CPU
    board_io_t io; // device handles for the shared I/O engine
    memory_interface_t io_interface; // registered at the $50000000 island
} quadra040_t;

// The shared block of the running 68040 Quadra (cfg->machine_context).
static inline quadra040_t *quadra040_st(config_t *cfg) {
    return (quadra040_t *)cfg->machine_context;
}

// What a board's built-in video is (quadra040_spec_t).
typedef struct quadra040_video {
    uint32_t vram_size; // VRAM fitted into the fixed 2 MiB aperture
    uint8_t version; // DAFB_Test bits 11:9 (3 on the Quadra 950's DAFB 3)
    bool ac842a; // AC842a-compatible RAMDAC (PCBR1, x555 16-bit mode)
    bool antelope; // the Antelope CLUT/DAC: PCBR1's mfg/rev nibble reads non-zero
} quadra040_video_t;

// --- Construction ------------------------------------------------------------

// What a board has of the devices the 040 boards share.
typedef struct quadra040_spec {
    bool sonic; // the SONIC Ethernet (a MEMC board may have none)
    quadra040_video_t video; // the built-in video
    const char *bridge; // the NuBus bridge's name in its log lines ("YANCC", "Kiwi"); NULL: no NuBus
    // The internal bus is machine.scsi[0] (the MCU boards, whose towers add
    // scsi[1]), else machine.scsi.
    bool scsi_indexed;
} quadra040_spec_t;

// The devices every 040 board has, built by the engine (machine_build.h):
// the 68k core with both VIAs, the board (`board_class`, its block the
// family's), the internal SCSI bus with its 53C96, the SONIC (`spec`), the
// EASC, the SWIM, the built-in video (machine.board.display, strapped to the
// description's monitor) and the NuBus bridge (machine.board.nubus_bridge).
struct object_emit;
struct machine_build_params;
struct class_desc;
void quadra040_children(struct object_emit *e, const struct machine_build_params *p, const m68k_board_desc_t *common,
                        const struct class_desc *board_class, const quadra040_spec_t *spec);

// The family construct's first step: the shared block's typed pointers, both
// VIAs on exact-rational clocks, the video and the bridge moved under the
// board, the bridge holding the NuBus slots.
void quadra040_construct(config_t *cfg, struct object *machine, const m68k_board_desc_t *common);

// The family connect's share: the 68k core's (the SCC's interrupt,
// `scc_irq` NULL for the family default, and the board's VIA hooks), the
// 53C96's interrupt on `scsi96_irq`, the SONIC's, the EASC's, the video's
// and the bridge's interrupts.
void quadra040_connect(config_t *cfg, void (*scc_irq)(void *, bool), void (*via1_output)(void *, uint8_t, uint8_t),
                       void (*via1_shift_out)(void *, uint8_t), void (*via2_output)(void *, uint8_t, uint8_t),
                       void (*scsi96_irq)(void *, bool));

// TurboSCSI (the MCU boards): the video's control readback carries the
// 53C96s' DRQ -- channel 0 the internal chip, channel 1 `scsi96_ext` (the
// towers' second 53C96, NULL elsewhere).
void quadra040_turbo_scsi(config_t *cfg, struct scsi_53c96 *scsi96_ext);

// The construction suffix: NuBus (the declared slot cards), their host
// regions projected into the page table, the I/O table checked and the
// debugger.  The cold-boot IRQ state is the family connect's.
void quadra040_build_finish(config_t *cfg, checkpoint_t *cp);

// Idle levels of the lines every board parks the same way: VIA1 port A to
// `via1_pa` (the identity straps), VIA1 CA1/CB1 high, VIA2 port A (the
// active-low slot requests) and its CA1 (/SLOTIRQ) and CB1 (sound) high.
void quadra040_idle_lines(config_t *cfg, uint8_t via1_pa);

// The bus-side physical resolver for the 040 walker: RAM at 0 through the
// full 1 GiB aperture, the ROM mirroring through its window.  -1 when out
// of memory.
int quadra040_build_bus_mmu(config_t *cfg);

// Install the board's island table and bind the device set every board
// shares: VIA1, VIA2, SCC, EASC, SWIM and the 53C96.
void quadra040_io_bind(config_t *cfg);

// Register the I/O island at $50000000 (repeating through $53FFFFFF).
void quadra040_map_island(config_t *cfg);

// Register the video: the controller's registers at $F9800000 as `regs_name`
// through `regs_iface`/`regs_ctx` (NULL: the DAFB's own face), and the VRAM
// at $F9000000 repeating through the 2 MB aperture, for the CPU's pages and
// the bus resolver alike.
void quadra040_map_video(config_t *cfg, const char *regs_name, const memory_interface_t *regs_iface, void *regs_ctx);

// Register the ROM aperture's overlay trip-wire and arm it; `map_ram` puts
// RAM at zero when it drops, `name` is the log prefix.
void quadra040_map_overlay(config_t *cfg, void (*map_ram)(config_t *cfg), const char *name);

// --- Lifecycle ---------------------------------------------------------------

// The shared half of the board's /RESET: the overlay re-arms, the video
// resets when `reset_video` (the MCU's DAFB is on the net, the MEMC's is
// not), the bus resolver goes back to off, the 53C96 resets.  The caller
// adds its own parts, then system_reset_common_devices.
void quadra040_bus_reset(config_t *cfg, bool reset_video);

// Delete what the shared construction made beside the engine: the bus
// resolver.
void quadra040_teardown(quadra040_t *q);

// Re-drive what a restored checkpoint derives: the /SLOTIRQ lines, a pending
// NuBus-controller error request, the bus resolver's TLB and VIA1's outputs.
// A restore step (machine_part_restored), after every block has loaded.
void quadra040_restore_lines(config_t *cfg);

// substrate.trigger_vbl: VIA1 CA1 (the 60.15 Hz chain), the NuBus cards'
// VBL, the image tick.  The video interrupt is the DAFB's own timing.
void quadra040_trigger_vbl(config_t *cfg);

// substrate.display: the built-in video's scanout.
struct display *quadra040_display(config_t *cfg);

// --- Interrupt wiring -----------------------------------------------------------

// Drive one /SLOTIRQ source (VIA2 PA bit 0-6, `active` in source polarity):
// sets the active-low PA input and re-resolves the CA1 aggregate.
void quadra040_slot_irq_source(config_t *cfg, int pa_bit, bool active);

// substrate.nubus_slot_irq: a card's /NMRQ lands on VIA2 PA(slot - 9)
// (slot $A -> PA1 .. $E -> PA5).
void quadra040_nubus_slot_irq(config_t *cfg, int slot, bool active);

// VIA1 outputs of the boards with the classic RTC and the VIA ADB
// transceiver: PA5 floppy head select; PB the RTC serial (bits 0-2) and
// the ADB state lines (bits 4-5).
void quadra040_via1_output(void *context, uint8_t port, uint8_t output);

// VIA2 outputs: nothing the model consumes (DFAC selects, soft power).
void quadra040_via2_output(void *context, uint8_t port, uint8_t output);

// EASC interrupt -> VIA2 CB1 (active low).
void quadra040_asc_irq(void *context, bool active);

// 53C96 INT -> VIA2 CB2 (active low).
void quadra040_scsi96_irq(void *context, bool active);

// SONIC INT -> VIA2 PA0 through the /SLOTIRQ aggregate.
void quadra040_sonic_irq(void *context, bool active);

// The NuBus controller's error request -> the level-7 (NMI) source.
void quadra040_yancc_irq(void *context, bool active);

// --- I/O island handler rows -------------------------------------------------

// The Ethernet MAC-address PROM ($08000): the eight bytes repeating.
uint8_t quadra040_prom_read(config_t *cfg, uint32_t win_off, uint32_t addr);
void quadra040_prom_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value);

// The SONIC ($0A000): 16-bit registers on 4-byte spacing.
uint8_t quadra040_sonic_read(config_t *cfg, uint32_t win_off, uint32_t addr);
void quadra040_sonic_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value);

// The YANCC / Kiwi register file ($28000).
uint8_t quadra040_yancc_read(config_t *cfg, uint32_t win_off, uint32_t addr);
uint8_t quadra040_yancc_peek(config_t *cfg, uint32_t win_off, uint32_t addr);
void quadra040_yancc_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value);

// --- Built-in video as a display device ------------------------------------------

// The DAFB's monitors, by strap (dafb.h's indexed numbering): every one a
// ROM was measured with (the passive codes plus the 16" on the extended
// probe), or the passive codes only.
bool quadra040_monitor_at(size_t i, const char **id, const char **monitor);
bool quadra040_monitor_passive_at(size_t i, const char **id, const char **monitor);
// The strap a monitor id names.
bool quadra040_monitor_sense(const char *id, uint8_t *out);

#endif // GS_MACHINES_MCU_QUADRA040_H
