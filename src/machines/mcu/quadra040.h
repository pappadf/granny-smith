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
// Each family's board object (machine.board) has a quadra040_t as the FIRST
// member of its state: the board's own decode and its pointers to the
// devices every 040 board shares, which the family's connect sets.  The
// island rows and the interrupt receivers below serve both.

#ifndef GS_MACHINES_MCU_QUADRA040_H
#define GS_MACHINES_MCU_QUADRA040_H

#include "checkpoint.h"
#include "m68k_board.h"
#include "m68k_board_io.h"
#include "m68k_board_overlay.h"
#include "memory.h"
#include "slot_irq.h"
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

// The state every 040 board's object (machine.board) starts with: the first
// member of mcu_board_state_t and memc_board_state_t, so quadra040_of()
// reaches it whichever family is running.  The board's own decode -- the
// island, the ROM overlay, the /SLOTIRQ aggregate, the SONIC write latch --
// and the concrete pointers to the peers it decodes and wires, which the
// family's connect sets (Connections, line.h).
typedef struct quadra040 {
    config_t *cfg; // the machine's infrastructure: memory map, CPU (log PCs), RAM image
    const m68k_board_desc_t *common; // the board's ROM window and island table
    const uint8_t *mac_prom; // the Ethernet MAC-address PROM's eight bytes
    // The family's RAM decode (from the board's own registers): what a drop
    // of the overlay and a load of a dropped overlay decode.
    void (*map_ram)(struct quadra040 *q);
    // Peers (the family's connect): the 68k core with both VIAs, the internal
    // SCSI bus (its 53C96 is scsi96), the SWIM, the VIA ADB transceiver, the
    // EASC, the video, the SONIC and the bridge.
    m68k_core_t core;
    struct scsi *scsi;
    struct floppy *floppy;
    struct adb *adb; // the VIA-driven ADB transceiver; NULL where an IOP or a Cuda has the bus
    struct asc *asc; // EASC (ASC-compatible core)
    struct dafb *dafb; // DAFB(-compatible) built-in video
    struct scsi_53c96 *scsi96; // the (first) NCR 53C96
    struct sonic *sonic; // DP83932 SONIC Ethernet (no wire); NULL on a board without one
    yancc_t *yancc; // the YANCC / Kiwi NuBus bridge (machine.board.nubus_bridge); NULL: no NuBus
    // The board's own state
    uint8_t sonic_byte2; // high byte latched from an in-flight SONIC register write
    // /SLOTIRQ aggregate: bit n set = the VIA2 PA n source is asserting
    // (Ethernet 0, NuBus $A-$E 1-5, built-in video 6).  CA1 follows the OR.
    uint8_t slot_pa_mask;
    // The lines the aggregate drives (active low, idle high): VIA2 PA0-PA6,
    // and /SLOTIRQ on VIA2 CA1.  Their levels follow the mask.
    line_t slot_pin[7];
    line_t slot_irq;
    slot_irq_check_t slot_check; // the consistency pass's view of it (slot_irq.h)
    m68k_board_overlay_t overlay; // ROM-at-zero until the aperture is touched
    board_io_t io; // device handles for the shared I/O engine
    memory_interface_t io_interface; // registered at the $50000000 island
} quadra040_t;

// The running 040 board's state (machine.board's data): for the substrate's
// hooks, which are called with the configuration.
quadra040_t *quadra040_of(config_t *cfg);

// The island's register-port rows the 040 boards' own registers sit on
// (board_io.h: BOARD_DEV_FAMILY + n); each slot is bound to the board.
#define QUADRA040_DEV(n)     ((board_dev_t)(BOARD_DEV_FAMILY + (n)))
#define QUADRA040_DEV_PROM   QUADRA040_DEV(0) // the MAC-address PROM
#define QUADRA040_DEV_SONIC  QUADRA040_DEV(1) // the SONIC's 16-bit registers on 4-byte spacing
#define QUADRA040_DEV_BRIDGE QUADRA040_DEV(2) // the YANCC / Kiwi register file
#define QUADRA040_DEV_MEMCTL QUADRA040_DEV(3) // the memory controller's registers (the family's port)
#define QUADRA040_DEV_NEXT   4 // the family's own slots from QUADRA040_DEV(QUADRA040_DEV_NEXT)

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
    // The VIAs' straps (their parameters): the input pins the board ties low.
    uint8_t via1_strap_low[2], via2_strap_low[2]; // port A, port B
} quadra040_spec_t;

// The devices every 040 board has, built by the engine (machine_build.h):
// the 68k core with both VIAs (strapped as `spec` says, on exact-rational
// clocks), the board (`board_class`, its own state the family's), the
// internal SCSI bus with its 53C96, the SONIC (`spec`), the EASC, the SWIM,
// the built-in video (machine.board.display, strapped to the description's
// monitor) and the NuBus bridge (machine.board.nubus_bridge).
struct object_emit;
struct machine_build_params;
struct class_desc;
void quadra040_children(struct object_emit *e, const struct machine_build_params *p, const m68k_board_desc_t *common,
                        const struct class_desc *board_class, const quadra040_spec_t *spec);

// The board's construct, its shared half: the state's own fields, the
// island's table and its claim at $50000000, and the ROM-aperture overlay
// (armed; `name` its log prefix) whose drop decodes the RAM through
// `map_ram`.  The family claims its RAM decode first.
void quadra040_board_init(quadra040_t *q, config_t *cfg, const m68k_board_desc_t *common, const uint8_t *mac_prom,
                          void (*map_ram)(quadra040_t *q), const char *name);

// The family connect's share: the board's peers from the machine node's
// children (the video and the bridge already under the board), the CPU
// MMU's strap, the shared device set bound into the island, the 68k core's
// connections as `w` says (its `board` the 040 board), the 53C96's
// interrupt on `scsi96_irq`, the SONIC's, the EASC's, the video's and the
// bridge's interrupts.  The video's apertures are the family's
// (quadra040_map_video).
void quadra040_connect(quadra040_t *q, struct object *machine, const m68k_board_wiring_t *w,
                       void (*scsi96_irq)(void *, bool));

// TurboSCSI (the MCU boards): the video's control readback carries the
// 53C96s' DRQ -- channel 0 the internal chip, channel 1 `scsi96_ext` (the
// towers' second 53C96, NULL elsewhere).
void quadra040_turbo_scsi(quadra040_t *q, struct scsi_53c96 *scsi96_ext);

// The connect's last step: the I/O table checked and the debugger.
void quadra040_connect_finish(quadra040_t *q);

// Register the video: the controller's registers at $F9800000 as `regs_name`
// through `regs_iface`/`regs_ctx` (NULL: the DAFB's own face), and the VRAM
// at $F9000000 repeating through the 2 MB aperture, for the CPU's pages and
// the 040 walker alike.
void quadra040_map_video(quadra040_t *q, const char *regs_name, const memory_interface_t *regs_iface, void *regs_ctx);

// A load of the board's block (its overlay in state `armed`): the overlay's
// decode is stale, a dropped overlay's RAM decodes from the registers just
// read, and the /SLOTIRQ lines take their levels from the loaded mask
// (nothing is driven: VIA2's pins are its own block's).
void quadra040_board_loaded(quadra040_t *q, bool armed);

// --- Lifecycle ---------------------------------------------------------------

// The shared half of the board's /RESET: the overlay re-arms, the video
// resets when `reset_video` (the MCU's DAFB is on the net, the MEMC's is
// not), the 53C96 resets (the CPU's MMU is reset with the CPU).  The caller
// adds its own parts, then system_reset_common_devices.
void quadra040_bus_reset(quadra040_t *q, bool reset_video);

// substrate.trigger_vbl: VIA1 CA1 (the 60.15 Hz chain), the NuBus cards'
// VBL, the image tick.  The video interrupt is the DAFB's own timing.
void quadra040_trigger_vbl(config_t *cfg);

// substrate.display: the built-in video's scanout.
struct display *quadra040_display(config_t *cfg);

// --- Interrupt wiring -----------------------------------------------------------

// Drive one /SLOTIRQ source (VIA2 PA bit 0-6, `active` in source polarity):
// sets the active-low PA input and re-resolves the CA1 aggregate.
void quadra040_slot_irq_source(quadra040_t *q, int pa_bit, bool active);

// substrate.nubus_slot_irq: a card's /NMRQ lands on VIA2 PA(slot - 9)
// (slot $A -> PA1 .. $E -> PA5).
void quadra040_nubus_slot_irq(config_t *cfg, int slot, bool active);

// VIA1's ports on the boards with the classic RTC and the VIA ADB
// transceiver: PA5 floppy head select; PB the RTC serial (bits 0-2) and the
// ADB state lines (bits 4-5).  (VIA2's ports carry nothing the model
// consumes -- DFAC selects, soft power -- and stay unconnected.)  Their
// context is the board (quadra040_t).
void quadra040_via1_pa(void *board, uint8_t output, uint8_t changed);
void quadra040_via1_pb(void *board, uint8_t output, uint8_t changed);

// 53C96 INT -> VIA2 CB2 (active low).  The board is the context.
void quadra040_scsi96_irq(void *board, bool active);

// --- Built-in video as a display device ------------------------------------------

// The DAFB's monitors, by strap (dafb.h's indexed numbering): every one a
// ROM was measured with (the passive codes plus the 16" on the extended
// probe), or the passive codes only.
bool quadra040_monitor_at(size_t i, const char **id, const char **monitor);
bool quadra040_monitor_passive_at(size_t i, const char **id, const char **monitor);
// The strap a monitor id names.
bool quadra040_monitor_sense(const char *id, uint8_t *out);

// --- I/O island rows ----------------------------------------------------------

// The board's own registers every 040 board decodes the same way, each a
// register-port row whose register is the window offset (board_io.h): the
// MAC-address PROM ($08000), the SONIC ($0A000) and the bridge ($28000),
// each charging `penalty_`.  Their ports are the board's.
#define QUADRA040_PROM_ROW(name_, penalty_)                                                                            \
    {0x08000, 0x0A000, QUADRA040_DEV_PROM, (penalty_), BOARD_IO_REG, NULL, NULL, (name_), .reg_mask = 0x1FFF}
#define QUADRA040_SONIC_ROW(penalty_)                                                                                  \
    {0x0A000, 0x0B100, QUADRA040_DEV_SONIC, (penalty_), BOARD_IO_REG, NULL, NULL, "sonic", .reg_mask = 0x1FFF}
#define QUADRA040_BRIDGE_ROW(name_, penalty_)                                                                          \
    {0x28000, 0x2A000, QUADRA040_DEV_BRIDGE, (penalty_), BOARD_IO_REG, NULL, NULL, (name_), .reg_mask = 0x1FFF}

#endif // GS_MACHINES_MCU_QUADRA040_H
