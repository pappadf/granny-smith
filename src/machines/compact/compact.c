// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// compact.c
// The compact Macintosh family: the PAL boards (Macintosh 128K, 512K, 512K
// enhanced and Plus) and the BBU boards (Macintosh SE, SE FDHD and Classic).
//
// One family serves all seven: they are the same 7.8336 MHz MC68000 with
// RAM at zero, the ROM at $400000, the SCC, the floppy controller, the one VIA
// and the 512 x 342 screen buffer fetched from the top of RAM.  What a model
// changes is data in its compact_board_t (hw_profile_t.board): whether it has
// the 5380, which floppy chip it carries, and which generation of general
// logic decodes it.  The BBU generation (Guide to the Macintosh Family
// Hardware, 2nd ed., ch. 3 and 4) differs in four wired facts, each a branch
// here: the keyboard and mouse are ADB devices behind the VIA shift register;
// the ROM overlay is dropped by the first ROM access, not by VIA PA4; PA4
// selects between the internal floppy drives instead; and PB6 masks the SCSI
// interrupt onto /IPL0.
//
// This file owns the whole lifecycle: init, teardown, the VIA/SCC/SCSI
// interrupt callbacks, the VBL trigger, and the hw_profile_t descriptors.

#include "board_io.h"
#include "config_seed.h"
#include "description.h"
#include "m68k_board.h"
#include "m68k_board_overlay.h"

#include "machine.h"
#include "machine_build.h"
#include "slot_tables.h"
#include "system_internal.h" // full config_t definition

#include "adb_transceiver.h"
#include "appletalk.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h"
#include "cpu.h"
#include "debug.h"
#include "display.h"
#include "display_class.h"
#include "floppy.h"
#include "image.h"
#include "iw_printer.h"
#include "keyboard.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "memory.h"
#include "memory_class.h"
#include "mouse.h"
#include "pram_defaults.h"
#include "ram_banks.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "shell.h"
#include "sound.h"
#include "sound_surface.h"
#include "via.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(compact_board);

// One compact model's board: the data the shared family branches on.
typedef struct compact_board {
    // The BBU generation (SE, SE FDHD, Classic): ADB, the access-dropped
    // overlay, PA4 drive select and the PB6 SCSI-interrupt mask.  False on
    // the PAL boards (128K, 512K, 512K enhanced, Plus).
    bool bbu;
    bool has_scsi; // an NCR 5380 at $580000 (Plus, SE, SE FDHD, Classic)
    floppy_type_t floppy_chip; // FLOPPY_TYPE_IWM, or FLOPPY_TYPE_SWIM (SE FDHD, Classic)
    // BBU boards with two internal drives (SE, SE FDHD): VIA PA4 is vDriveSel,
    // steering /ENBL1 between the lower and the upper internal drive, so the
    // second drive position is the upper internal drive and the external port
    // (/ENBL2) is not modelled.  False: the second position is the external
    // drive on /ENBL2 and no upper drive is fitted; the Classic has one
    // internal drive and gives PA4 no such job.
    bool drive_select;
    // The 128K and 512K: the single-sided 400K drive has no speed control of
    // its own, so the board's disk-speed PWM (the sound buffer's low bytes)
    // sets its spindle (compact_pwm_rpm).
    bool pwm_disk_speed;
    // The Plus: its 128 KB ROM is disabled wherever A17 = 1 (Guide 2e,
    // Figure 3-2 note), so each 256 KB stride of the ROM window holds the
    // ROM once and nothing above it -- the hole the Plus ROM's SCSI probe
    // tests.  The other boards repeat their ROM without holes (Figures 3-1
    // and 3-3; the 64 KB ROM of the 128K/512K is drawn the same way).
    bool rom_a17_hole;
    // The IWM/SWIM select's window: the Plus decodes $C00000-$DFFFFF, the
    // 128K/512K $D00000-$DFFFFF (Guide 2e, Figures 3-2 and 3-1); 0 is the
    // BBU boards' $D80000-$DFFFFF.
    uint32_t floppy_base;
    // The 128K and 512K: the 20-byte RTC, without the extended (XPRAM)
    // commands of the 256-byte part the 512K enhanced introduced (rtc.h).
    bool rtc_20byte;
    // The SCC's PCLK, the clock its internal logic runs on (Hz).  The PAL
    // boards and the SE run it from C3.7M (3.672 MHz); the Classic, which
    // Apple lists among the "newer Macintoshes", from C8M (7.8336 MHz):
    // Macintosh Hardware Overview, rev. 2 (1991), p. 53.
    uint32_t scc_pclk_hz;
} compact_board_t;

// The model's board descriptor (hw_profile_t.board).
static inline const compact_board_t *compact_board(config_t *cfg) {
    return (const compact_board_t *)cfg->machine->board;
}

// The built-in video (machine.board.display): the 512 x 342 screen fetched
// from one of two buffers near the top of RAM.  Its state is which buffer it
// scans, which the board's VIA PA6 selects.
typedef struct compact_video {
    // The display descriptor: `bits` flips between the main and alternate
    // buffers each time PA6 toggles; fb_dirty is set on every change so the
    // renderer re-uploads.
    display_t display;
    bool main; // PA6 vPage2: the main screen buffer, else the alternate
    uint8_t *ram; // the RAM it fetches from, and how much there is
    uint32_t ram_size;
    display_fb_node_t fb_node; // how its framebuffer view reads it
    struct object *fb; // machine.board.display.framebuffer
} compact_video_t;

// The board (machine.board): the glue logic's own state -- the overlay, the
// decode of each chip's aperture, the levels it latched -- its own children,
// the PWM sound, the PAL boards' keyboard and mouse and the video, and the
// chips beside it under the machine that it decodes and drives (its peers,
// named by the family's connect).
typedef struct compact_state {
    sound_t *sound; // PWM sound (VIA-driven)
    mouse_t *mouse; // the PAL boards' quadrature mouse and M0110 keyboard
    keyboard_t *keyboard;
    compact_video_t *video;
    // The ROM overlay.  PAL boards: it follows VIA PA4 (vOverlay) as the
    // address decoder sees it, armed while the ROM answers reads at $000000
    // (Guide 2e, ch. 3); the line is pulled up, so it is high whenever PA4 is
    // not driven -- at power-on and after /RESET.  BBU boards: it is
    // access-triggered (Guide 2e, ch. 3: "The BBU switches from the ROM
    // overlay address map to the normal address map the first time an access
    // is made in the range $40 0000 through $5F FFFF").
    m68k_board_overlay_t overlay;
    // BBU boards: the 5380's IRQ output, before the PB6 mask.
    bool scsi_irq;
    // The VIA's aperture, decoded by the board (compact_via_row): $E80000,
    // 512 KB, RS3..RS0 on A12..A9, the chip on the upper byte lane.
    board_io_row_dev_t via_decode;
    // The SCC's aperture ($800000, 4 MB): A/B on A1, D/C on A2, every byte
    // lane, wide cycles open bus.
    board_io_row_dev_t scc_decode;
    // The 5380's aperture ($580000, 512 KB): A6..A4 select the register, A9
    // is /DACK (the pseudo-DMA alias), wide cycles open bus.
    board_io_row_dev_t scsi_decode;
    // The floppy controller's aperture ($D80000, 512 KB)
    board_io_row_dev_t floppy_decode;
    struct object *board_object; // the board's node (machine.board)
    config_t *cfg; // the machine the board is (its lifecycle's way back)
    // A level the board drives, latched from VIA1's port A as the board saw
    // it (saved: a restore does not re-derive it from the VIA): BBU PA4
    // vDriveSel, the floppy's drive select -- high steers /ENBL1 to the
    // upper internal drive.  The floppy reads it (floppy_drive_sel_in).
    line_t drive_sel;
    // Its peers under the machine (compact_connect)
    via_t *via1;
    scc_t *scc;
    rtc_t *rtc;
    adb_xcvr_t *adb; // the BBU boards' ADB transceiver; NULL on the PAL boards
    scsi_t *scsi; // NULL on the 128K and 512K
    floppy_t *floppy;
    ram_banks_t ram; // the RAM decode (ram_banks.h)
} compact_state_t;

// The VIA's aperture: the 6522's register select on A12..A9 (16 registers
// $200 apart), on the upper byte of the 16-bit bus -- the odd halves float
// and read zero -- mirrored through the 512 KB the address decoder gives it.
#define COMPACT_VIA_BASE 0x00E80000u
#define COMPACT_VIA_SIZE 0x00080000u
static const board_io_range_t compact_via_rows[] = {
    {.base = 0,
     .end = COMPACT_VIA_SIZE,
     .device = BOARD_DEV_VIA1,
     .xform = BOARD_IO_REG,
     .debug_name = "via",
     .reg_shift = 9,
     .reg_mask = 15,
     .lane_mask = 1,
     .lane_sel = 0,
     .lane_idle = 0},
    {0}
};

// The SCC's aperture: A/B on A1, D/C on A2, every byte lane.  Reads and
// writes share it (the Plus reads at $9xxxxx and writes at $Bxxxxx; the
// model has always decoded both directions across the 4 MB).
#define COMPACT_SCC_BASE 0x00800000u
#define COMPACT_SCC_SIZE 0x00400000u
static const board_io_range_t compact_scc_rows[] = {
    {.base = 0,
     .end = COMPACT_SCC_SIZE,
     .device = BOARD_DEV_SCC,
     .xform = BOARD_IO_REG,
     .debug_name = "SCC",
     .reg_shift = 1,
     .reg_mask = 3},
    {0}
};

// ============================================================
// Forward declarations for the family callbacks
// ============================================================

static void compact_via_pa(void *context, uint8_t output, uint8_t changed);
static void compact_via_pb(void *context, uint8_t output, uint8_t changed);
static void compact_via_shift_out(void *context, uint32_t byte);
static void compact_via_irq(void *context, bool active);
static void compact_scc_irq(void *context, bool active);
static void compact_update_ipl(config_t *cfg, int source, bool active);

// Interrupt source bits in the router's irq, matching the M68K_BOARD_IRQ_* /
// AV_IRQ_* convention.  These are a source MASK, not an IPL level: the PALs
// (or the BBU) derive the level from the set of asserted sources
// (compact_update_ipl).  The Lisa's identically-named lisa_update_ipl()
// really does take a level, so two adjacent 68000 families used one signature
// with opposite meanings.
#define COMPACT_IRQ_VIA  (1u << 0)
#define COMPACT_IRQ_SCC  (1u << 1)
#define COMPACT_IRQ_SCSI (1u << 2) // BBU boards only: the 5380 IRQ, PB6-masked

// The routing: the SCC on /IPL1 (level 2) wins over the VIA -- and, on the
// BBU boards, the SCSI controller -- on /IPL0 (level 1).
static const machine_irq_route_t compact_irq_routes[] = {
    {COMPACT_IRQ_SCC,                    2},
    {COMPACT_IRQ_VIA | COMPACT_IRQ_SCSI, 1},
    {0,                                  0}, // sentinel
};

#define COMPACT_SCSI_BASE 0x580000UL
#define COMPACT_SCSI_SIZE 0x080000UL
// The 5380's decode within every 1 KB of the aperture: A9 is /DACK at
// register 0's offsets (a read takes the input-data latch, a write the
// pseudo-DMA handshake), and otherwise A6..A4 select the register on every
// byte lane (A0 is ignored).
static const board_io_range_t compact_scsi_rows[] = {
    {.base = 0x200, .end = 0x210, .device = BOARD_DEV_SCSI, .xform = BOARD_IO_DACK, .debug_name = "scsi"},
    {.base = 0,
     .end = 0x400,
     .device = BOARD_DEV_SCSI,
     .xform = BOARD_IO_REG,
     .debug_name = "scsi",
     .reg_shift = 4,
     .reg_mask = 7},
    {0},
};

// ROM start in the 24-bit address space (== the RAM ceiling of 4 MB)
#define COMPACT_ROM_START 0x400000UL
// ROM region end: every compact selects the ROM through $4FFFFF (Guide 2e,
// Figures 3-1 to 3-3; the SE text: "$40 0000 through $4F FFFF ... selects
// the ROM"); $500000-$57FFFF decodes nothing.
#define COMPACT_ROM_END 0x500000UL

// The 2.5 MB SIMM configuration, and the 2 MB row it starts with
#define COMPACT_RAM_2_5MB   0x280000UL
#define COMPACT_RAM_ROW_2MB 0x200000UL

// The RAM image the PALs' overlay map places at $600000 (Inside Macintosh III)
#define COMPACT_OVLY_RAM_START 0x600000UL
#define COMPACT_OVLY_RAM_END   0x800000UL

// The IWM/SWIM window ($DFE1FF is the chip's base; A9-A12 select the
// register): the BBU boards' default, and the end of every board's window
// (compact_board_t.floppy_base).
#define COMPACT_FLOPPY_BASE 0xD80000UL
#define COMPACT_FLOPPY_END  0xE00000UL
// The IWM's (or the SWIM's) window: A12..A9 on the chip's four select pins,
// a $200 stride.  The chip rides the low byte lane, but the model has always
// let either lane reach it; a wide cycle reads open bus.
static const board_io_range_t compact_floppy_rows[] = {
    {.base = 0,
     .end = 0x200000,
     .device = BOARD_DEV_FLOPPY,
     .xform = BOARD_IO_REG,
     .debug_name = "floppy",
     .reg_shift = 9,
     .reg_mask = 15},
    {0},
};

// The screen buffers, measured down from the top of RAM (ScrnBase is
// MemTop - $5900 on every compact model; the alternate buffer sits $8000
// below it).
#define COMPACT_SCREEN_FROM_TOP  0x5900u
#define COMPACT_ALT_SCREEN_BELOW 0x8000u

// Switch between main and alternate video buffer addresses.
// Main buffer is at top of RAM minus COMPACT_SCREEN_FROM_TOP; alternate is
// COMPACT_ALT_SCREEN_BELOW bytes lower.
// Both addresses scale with installed RAM -- `ScrnBase`/`ScrnAlt` are
// computed from physical RAM size by the ROM boot code, so a Plus with 1 MB
// has its framebuffer at $FA700, not $3FA700, and a 128K at $1A700.  Updates
// the descriptor's `bits` field and marks the framebuffer dirty so the
// renderer re-uploads on the next frame.
static void compact_video_select(compact_video_t *v, bool main) {
    if (v->display.bits && v->main == main)
        return; // the buffer did not change: nothing to redraw
    v->main = main;
    uint32_t addr = v->ram_size - COMPACT_SCREEN_FROM_TOP - (main ? 0 : COMPACT_ALT_SCREEN_BELOW);
    v->display.bits = v->ram + addr;
    display_mark_dirty(&v->display);
}

// The built-in video's raster as the machine's display (display_role_ops_t):
// NULL before a buffer is selected.
static display_t *compact_video_display(void *self) {
    compact_video_t *v = self;
    return v->display.bits ? &v->display : NULL;
}
static const display_role_ops_t compact_video_role = {.display = compact_video_display};

// The video's block: which buffer it scans.
static void video_life_save(void *self, checkpoint_t *cp) {
    compact_video_t *v = self;
    CP_FIELD(system_write_checkpoint_data, cp, v->main);
}
static void video_life_load(void *self, checkpoint_t *cp) {
    compact_video_t *v = self;
    bool main = true;
    CP_FIELD(system_read_checkpoint_data, cp, main);
    compact_video_select(v, main);
}
static const object_life_t compact_video_life = {.save = video_life_save, .load = video_life_load};

// The framebuffer view's descriptor (NULL before a buffer is selected).
static display_t *compact_fb_resolve(void *owner) {
    compact_video_t *v = owner;
    return v->display.bits ? &v->display : NULL;
}

// The scanned buffer's guest physical address: an offset into main RAM,
// which sits at 0 once the ROM overlay is off.
static uint64_t compact_fb_base(void *owner) {
    compact_video_t *v = owner;
    return v->display.bits ? (uint64_t)(v->display.bits - v->ram) : 0;
}

// Built by the engine (machine_build.h): the descriptor over the main buffer,
// which is what an undriven PA6 selects; a restore's block replaces it.  A
// cold boot blanks both buffers, so it scans out black rather than the white
// that zeroed DRAM gives at 1 bpp.  The framebuffer IS main RAM, so this only
// touches the two visible windows, and only before the guest runs -- the
// ROM's RAM test writes and reads back its own patterns over them regardless.
static void *compact_video_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    compact_video_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    v->display = (display_t){.width = 512, .height = 342, .stride = 512 / 8, .format = PIXEL_1BPP_MSB};
    v->display.shape_dirty = true;
    v->ram = ram_native_pointer(cfg->memory_map, 0);
    v->ram_size = memory_ram_size(cfg->memory_map);
    // Both screen buffers start black (a restore's RAM block, loaded after
    // the build, holds the live ones)
    size_t screen_bytes = (size_t)v->display.stride * v->display.height;
    uint8_t fill = display_black_fill(v->display.format);
    for (int main_buf = 0; main_buf <= 1; main_buf++)
        memset(v->ram + v->ram_size - COMPACT_SCREEN_FROM_TOP - (main_buf ? 0 : COMPACT_ALT_SCREEN_BELOW), fill,
               screen_bytes);
    compact_video_select(v, true);
    // The view machine.screen.source refers to
    v->fb_node = (display_fb_node_t){.owner = v, .resolve = compact_fb_resolve, .base = compact_fb_base};
    v->fb = display_attach_framebuffer(self, &v->fb_node);
    return v;
}
static void compact_video_destroy(void *state, config_t *cfg) {
    (void)cfg;
    compact_video_t *v = state;
    object_destroy(&v->fb); // before the engine deletes the display node
    free(state);
}
static const object_build_ops_t compact_video_build = {.construct = compact_video_construct,
                                                       .destroy = compact_video_destroy};

// ============================================================
// Memory layout
// ============================================================

// PAL boards: what else the overlay map changes (the overlay object's
// on_change hook).  The ROM itself is the shared object's FOLLOW_READS steer:
// on maps the ROM image over the bottom of the address space for reads, off
// puts RAM back, and writes reach RAM throughout.  The ROM drops it a few
// instructions after the reset vector (CLR of PA4 at $4000D2 in the Plus v3
// ROM), before it touches RAM; until then its reset vectors at $0/$4 are the
// ROM's own.
//
// The overlay map also places RAM at $600000 ("RAM is placed starting at
// $600000", Inside Macintosh, vol. III, ch. 2; its ovlyRAM/ovlyScreen
// equates): the 64 KB ROM runs its memory test and draws its error screen
// there before it clears vOverlay.  The image is RAM from offset 0 (the 2 MB
// window never reaches a 2.5 MB board's second row), wrapping on a smaller
// board; it goes away with the overlay, leaving the range empty.
static void compact_pal_overlay_changed(void *owner, bool on) {
    memory_decode_changed(((compact_state_t *)owner)->cfg->memory_map, COMPACT_OVLY_RAM_START,
                          COMPACT_OVLY_RAM_END - COMPACT_OVLY_RAM_START);
    LOG(2, "ROM overlay %s", on ? "on: ROM at $000000" : "off: RAM at $000000");
}

// The PAL overlay map's RAM image at $600000: RAM from offset 0 while the
// overlay is on, wrapping on a smaller board; nothing once it is off.
static void compact_resolve_ovly_ram(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    compact_state_t *st = owner;
    config_t *cfg = st->cfg;
    if (!st->overlay.armed)
        return;
    uint32_t a = page << MEM_PAGE_SHIFT;
    uint8_t *host =
        ram_native_pointer(cfg->memory_map, 0) + (a - COMPACT_OVLY_RAM_START) % memory_ram_size(cfg->memory_map);
    *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
}

// The PAL boards' Phase Read area -- a STUB.  On hardware the value read tells
// the ROM whether the video and CPU clocks are in phase (Guide p.122, below);
// the emulator's clocks always are, so every read answers 0 and the phase
// adjustment loop is never exercised.  `log.set class=compact_board level=4` shows the reads.
static uint8_t compact_phase_read_uint8(void *dev, uint32_t addr) {
    (void)dev;
    LOG(4, "Phase Read (byte) at $%06x: not modelled, reads 0", addr);
    return 0;
}
static uint16_t compact_phase_read_uint16(void *dev, uint32_t addr) {
    (void)dev;
    LOG(4, "Phase Read (word) at $%06x: not modelled, reads 0", addr);
    return 0;
}
static uint32_t compact_phase_read_uint32(void *dev, uint32_t addr) {
    (void)dev;
    LOG(4, "Phase Read (long) at $%06x: not modelled, reads 0", addr);
    return 0;
}

// Populate the family memory layout in the page table.
// Called from compact_init() after memory_map_init() and cpu_init().
// Guide to the Macintosh Family Hardware, 2nd edition, page 122:
// At system startup, the OS reads an address in $F00000–$F7FFFF ("Phase Read")
// to verify that high-frequency timing signals are in phase (PAL boards).
// RAM and its images below the ROM: installed RAM at zero, then repeated
// through the unused space up to $400000.  The decoder does not gate the
// range, so accesses there wrap physically into installed RAM ("All unused
// RAM space is occupied by repeated RAM images", Guide 2e, Figure 3-3); the
// Plus ROM's exception save area at $3FFC80 relies on it -- on a 1 MB Plus
// that address is RAM at $0FFC80.  A 2.5 MB board has two unequal rows: the
// 1 MB-SIMM row's 2 MB at $000000 and the 256 KB-SIMM row's 512 KB at
// $200000, which repeats through the rest of its row's 2 MB window (A21
// picks the row) -- not a wrap of the 2.5 MB total, which would alias
// $280000 onto $000000.  The SE ROM's memory sizing depends on it (Guide 2e,
// ch. 5, Figures 5-2 to 5-4).
static void compact_map_ram(compact_state_t *st) {
    config_t *cfg = st->cfg;
    uint32_t ram_size = memory_ram_size(cfg->memory_map);
    uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
    ram_banks_claim(cfg->memory_map, &st->ram, 0, COMPACT_ROM_START, "RAM");
    if (ram_size == COMPACT_RAM_2_5MB) {
        const ram_window_t rows[2] = {
            {0,                   COMPACT_RAM_ROW_2MB,                     ram,                       COMPACT_RAM_ROW_2MB},
            {COMPACT_RAM_ROW_2MB, COMPACT_ROM_START - COMPACT_RAM_ROW_2MB, ram + COMPACT_RAM_ROW_2MB,
             COMPACT_RAM_2_5MB - COMPACT_RAM_ROW_2MB                                                                     },
        };
        ram_banks_decode(&st->ram, rows, 2);
    } else {
        ram_banks_decode(&st->ram, &(ram_window_t){0, COMPACT_ROM_START, ram, ram_size}, 1);
    }
}

// The ROM's window, $400000-$4FFFFF: the image mirrored, read-only.  On the
// Plus (compact_board_t.rom_a17_hole) A17 relative to the ROM base disables
// the 128 KB ROM: of every 256 KB stride the first half is the ROM, the
// second nothing.  Every other board repeats its image without holes.
static void compact_resolve_rom(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    config_t *cfg = ((compact_state_t *)owner)->cfg;
    uint32_t rom_pages = cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint32_t stride = compact_board(cfg)->rom_a17_hole ? rom_pages * 2 : rom_pages;
    uint32_t in_cycle = (page - (COMPACT_ROM_START >> MEM_PAGE_SHIFT)) % stride;
    if (in_cycle >= rom_pages)
        return; // A17 = 1 on the Plus: nothing decodes here
    *rd = (decode_side_t){.kind = DECODE_HOST,
                          .host = ram_native_pointer(cfg->memory_map, memory_ram_size(cfg->memory_map)) +
                                  (in_cycle << MEM_PAGE_SHIFT)};
    *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// The family memory layout: the board's claims on the address space
// (memory.h), and the Phase Read device.  Called from the board's construct,
// once the memory map exists.  Guide to the Macintosh Family Hardware,
// 2nd edition, page 122: at system startup, the OS reads an address in
// $F00000-$F7FFFF ("Phase Read") to verify that high-frequency timing
// signals are in phase (PAL boards).
static void compact_memory_layout_init(compact_state_t *st) {
    config_t *cfg = st->cfg;
    const compact_board_t *board = compact_board(cfg);
    compact_map_ram(st); // the strapped decode, once
    memory_claim(cfg->memory_map, &(decode_claim_t){.owner = st,
                                                    .base = COMPACT_ROM_START,
                                                    .size = COMPACT_ROM_END - COMPACT_ROM_START,
                                                    .level = 1,
                                                    .resolve = compact_resolve_rom,
                                                    .name = "ROM"});

    // Register the Phase Read device (PAL boards: the BBU has none)
    if (!board->bbu) {
        // The overlay map's RAM image at $600000 comes and goes with the
        // overlay (compact_pal_overlay_changed)
        memory_claim(cfg->memory_map, &(decode_claim_t){.owner = st,
                                                        .base = COMPACT_OVLY_RAM_START,
                                                        .size = COMPACT_OVLY_RAM_END - COMPACT_OVLY_RAM_START,
                                                        .level = 2,
                                                        .resolve = compact_resolve_ovly_ram,
                                                        .name = "overlay RAM image"});
        memory_interface_t phase_read;
        memset(&phase_read, 0, sizeof(phase_read));
        phase_read.read_uint8 = &compact_phase_read_uint8;
        phase_read.read_uint16 = &compact_phase_read_uint16;
        phase_read.read_uint32 = &compact_phase_read_uint32;
        memory_map_add(cfg->memory_map, 0x00F00000, 0x00080000, "Phase Read", &phase_read, NULL);
    }
}

// BBU boards: register the overlay's ROM aperture as its trigger device and
// arm it.  Called once the RAM and ROM pages are in place.
static void compact_bbu_overlay_init(compact_state_t *st) {
    config_t *cfg = st->cfg;
    m68k_board_overlay_init(&st->overlay, cfg, st, COMPACT_ROM_START, COMPACT_ROM_END, cfg->machine->name);
    m68k_board_overlay_claim(&st->overlay);
    m68k_board_overlay_arm(&st->overlay);
}

// ============================================================
// The board: machine.board and its own children
// ============================================================

// The board's block: whether the ROM overlay is armed, and the port levels
// it latched.  The board holds the state its decode and its functions act
// on, so a restore re-derives nothing from a VIA line (the BBU's overlay is
// no line at all: it drops on an access).
#define COMPACT_BOARD_CP_FIELDS(OP, cp, st)                                                                            \
    CP_FIELD(OP, cp, (st)->overlay.armed);                                                                             \
    CP_FIELD(OP, cp, (st)->drive_sel.level)

// Save the board's block (board_life_load reads the same fields).
static void board_life_save(void *self, checkpoint_t *cp) {
    compact_state_t *st = self;
    COMPACT_BOARD_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the board's block over the board as built (the overlay armed): the
// decode that follows the overlay -- its own pages and, on the PAL boards,
// the overlay map's RAM image at $600000 -- is marked stale, and no change
// hook runs.  The drive-select level is restored as the board's own; the
// floppy reads it when it next selects a drive.
static void board_life_load(void *self, checkpoint_t *cp) {
    compact_state_t *st = self;
    bool armed = true, upper_drive = false;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    CP_FIELD(system_read_checkpoint_data, cp, upper_drive);
    m68k_board_overlay_loaded(&st->overlay, armed);
    if (!compact_board(st->cfg)->bbu)
        memory_decode_changed(st->cfg->memory_map, COMPACT_OVLY_RAM_START,
                              COMPACT_OVLY_RAM_END - COMPACT_OVLY_RAM_START);
    line_restore(&st->drive_sel, upper_drive);
}

// The board's share of its /RESET net: "MC68000, VIA, SWIM, SCC, SCSI, BBU"
// (Guide 2e, Table 14-2; the PAL boards have the IWM where that list says
// SWIM), each of the others reset by its own class.  The overlay is re-armed
// -- on a PAL board the VIA comes back with every pin an input, so PA4
// floats high and the overlay is on again; the BBU re-arms its own -- which
// is what lets machine.reset fetch the reset vectors from $0/$4.
//
// Not for the guest's own RESET instruction: the System's restart code runs
// on in low RAM after it (7.1 and 7.5: `RESET; CMPI.W #$067C,-2(A2)`, a
// second compare and `JMP (A2)` to the ROM, from wherever the heap put it),
// so the overlay is not back over that RAM while those instructions are
// fetched.  How late a real board brings it back is not known; the ROM the
// code jumps to drops it at once, so here it stays as it was.
//
// PA4 (vDriveSel) floats too, which selects the lower drive: the VIA's reset
// drives no output callback, so the board puts its select line back rather
// than wait for the ROM to rewrite the pin.
static void board_life_reset(void *self) {
    compact_state_t *st = self;
    if (!system_reset_cpu_runs_on())
        m68k_board_overlay_arm(&st->overlay); // unconditionally: the pages may have changed since
    if (compact_board(st->cfg)->drive_select)
        line_set(&st->drive_sel, false);
}

static const object_life_t compact_board_life = {
    .save = board_life_save, .load = board_life_load, .reset = board_life_reset};

static const class_desc_t compact_video_class = {
    .build = &compact_video_build,
    .name = "compact_video",
    .role = "display",
    .role_ops = &compact_video_role,
    .doc = "The compact Macintosh's built-in video: the main or alternate screen buffer out of main RAM",
    .life = &compact_video_life,
};

// The board's parameters: its generation.
typedef struct compact_board_params {
    bool bbu;
} compact_board_params_t;

// The board's own children: the PWM sound, on the PAL boards the keyboard
// and mouse it decodes (the BBU's are on ADB), and the built-in video.
static void compact_board_children(const void *params, struct object_emit *e) {
    const compact_board_params_t *p = params;
    object_emit_with(e, "sound", sound_class_named("pwm_sound"), &sound_build_ops, 0, NULL);
    if (!p->bbu) {
        object_emit_child(e, "mouse", &mouse_object_class, NULL);
        object_emit_child(e, "keyboard", &keyboard_object_class, NULL);
    }
    object_emit_child(e, "display", &compact_video_class, NULL);
}

// The board's own state, with typed pointers to its children, and its
// decode: RAM, ROM, the overlay and each chip's aperture, whose chip the
// family's connect names (compact_connect).
static void *compact_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    const compact_board_t *board = compact_board(cfg);
    compact_state_t *st = calloc(1, sizeof *st);
    if (!st)
        return NULL;
    st->cfg = cfg;
    st->board_object = self;
    st->sound = machine_built_child(cfg, self, "sound");
    st->mouse = machine_built_child(cfg, self, "mouse");
    st->keyboard = machine_built_child(cfg, self, "keyboard");
    st->video = machine_built_child(cfg, self, "display");

    // The family memory layout (RAM/ROM page table + Phase Read).  Power-on:
    // nothing drives PA4 yet, so the pull-up holds the overlay on; the BBU
    // arms its own access-dropped overlay.  A restore loads whether it is
    // armed with the board's block.
    compact_memory_layout_init(st);
    if (board->bbu)
        compact_bbu_overlay_init(st);
    else {
        m68k_board_overlay_init_line_reads(&st->overlay, cfg, st, cfg->machine->name, compact_pal_overlay_changed);
        m68k_board_overlay_claim(&st->overlay);
        m68k_board_overlay_arm(&st->overlay);
    }

    // The SCC's and the VIA's apertures
    st->scc_decode = (board_io_row_dev_t){
        .rows = compact_scc_rows, .mirror = ~0u, .port = &scc_reg_port, .unmapped_read = 0xFF, .wide_open_bus = true};
    memory_map_add(cfg->memory_map, COMPACT_SCC_BASE, COMPACT_SCC_SIZE, "SCC", &board_io_row_iface, &st->scc_decode);
    st->via_decode =
        (board_io_row_dev_t){.rows = compact_via_rows, .mirror = ~0u, .port = &via_reg_port, .unmapped_read = 0};
    memory_map_add(cfg->memory_map, COMPACT_VIA_BASE, COMPACT_VIA_SIZE, "via", &board_io_row_iface, &st->via_decode);

    if (board->has_scsi) {
        // Where the 5380 answers is this machine's decode, not the chip
        // model's.  Guide to the Macintosh Family Hardware, 2nd ed., ch. 3:
        // the SCSI controller's eight registers are selected by A6 through A4,
        // while "A18 through A10, A8, A7, and A3 through A1 have no
        // significance for the SCSI in the Macintosh Plus computer, so there
        // are thousands of possible addresses that will access the same
        // register" -- which is why a whole half-megabyte answers rather than
        // the 128 bytes the register file occupies.  The SE's BBU keeps the
        // same decode.
        st->scsi_decode = (board_io_row_dev_t){.rows = compact_scsi_rows,
                                               .mirror = 0x3FF,
                                               .port = &ncr5380_reg_port,
                                               .unmapped_read = 0xFF,
                                               .wide_open_bus = true};
        memory_map_add(cfg->memory_map, COMPACT_SCSI_BASE, COMPACT_SCSI_SIZE, "scsi", &board_io_row_iface,
                       &st->scsi_decode);
    } else {
        // No 5380, so nothing drives the data bus there: it holds the word the
        // 68000 fetched last.  The one reader is the Plus ROM's revision 1,
        // whose VIA interrupt handler tests the 5380's IRQ bit (bit 4) on the
        // 512K enhanced too; the word is its next instruction, BEQ.S ($67xx),
        // bit 4 clear: no SCSI interrupt.  Read here as zeros.
        static const board_io_range_t empty_rows[] = {{0}};
        st->scsi_decode = (board_io_row_dev_t){.rows = empty_rows, .mirror = ~0u, .unmapped_read = 0};
        memory_map_add(cfg->memory_map, COMPACT_SCSI_BASE, COMPACT_SCSI_SIZE, "no scsi", &board_io_row_iface,
                       &st->scsi_decode);
    }

    // Either floppy chip answers in the same window, through the same A12..A9
    // decode
    st->floppy_decode = (board_io_row_dev_t){.rows = compact_floppy_rows,
                                             .mirror = ~0u,
                                             .port = &floppy_reg_port,
                                             .unmapped_read = 0xFF,
                                             .wide_open_bus = true};
    uint32_t floppy_base = board->floppy_base ? board->floppy_base : COMPACT_FLOPPY_BASE;
    memory_map_add(cfg->memory_map, floppy_base, COMPACT_FLOPPY_END - floppy_base, "floppy", &board_io_row_iface,
                   &st->floppy_decode);
    return st;
}

OBJECT_DESTROY_WITH(compact_board_destroy, void, free)

// The board's entry
static const param_field_t compact_board_fields[] = {
    PARAM_FIELD(compact_board_params_t, bbu, PARAM_BOOL, "bbu"),
};
static const object_build_ops_t compact_board_build = {
    PARAM_FIELDS(compact_board_fields), .children = compact_board_children, .construct = compact_board_construct,
    .destroy = compact_board_destroy};

static const class_desc_t compact_board_class = {
    .build = &compact_board_build,
    .params_size = sizeof(compact_board_params_t),
    .name = "compact_board",
    .doc = "The compact Macintosh's glue logic (PAL or BBU): the address decoder, the ROM overlay and the board's own "
           "functions",
    .life = &compact_board_life,
};

// ============================================================
// SCSI interrupt (BBU boards)
// ============================================================

// True when VIA PB6 (vH4) reads low: the SCSI IRQ reaches /IPL0.  "When this
// bit is set high, interrupts on the SCSI controller's IRQ line are disabled"
// (Guide 2e, Table 4-12); the pin is pulled up, so undriven it is high.
static bool compact_scsi_irq_enabled(compact_state_t *st) {
    const port8_t *pb = via_port(st->via1, 1);
    return !((pb->known ? pb->seen : pb->pull) & 0x40);
}

// Re-derive the SCSI source from the chip's line and the PB6 mask.
static void compact_scsi_irq_update(compact_state_t *st) {
    compact_update_ipl(st->cfg, COMPACT_IRQ_SCSI, st->scsi_irq && compact_scsi_irq_enabled(st));
}

// The 5380's IRQ output changed.  DRQ raises no interrupt on these boards:
// "The DRQ interrupt signal ... does not generate an MC68000 interrupt in the
// Macintosh SE" (Guide 2e, ch. 3).
static void compact_scsi_irq(void *context, bool irq) {
    compact_state_t *st = context;
    st->scsi_irq = irq;
    compact_scsi_irq_update(st);
}

// ============================================================
// Init / Teardown
// ============================================================

// The machine's objects: the infrastructure, the chips the board decodes,
// the board itself, the input and the storage controllers, in the order they
// are built (machine_build.h).
static void compact_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const hw_profile_t *m = p->profile;
    const compact_board_t *board = (const compact_board_t *)m->board;
    object_emit_child(e, "memory", &memory_class,
                      &(memory_params_t){.address_bits = m->address_bits,
                                         .ram_size = p->ram_kb * 1024u,
                                         .rom_size = m->rom_size,
                                         .bus_err = MEMORY_BUS_ERR_NONE, // no bus-error watchdog
                                         .rom = &p->rom});
    // Average CPI for the 7.8336 MHz 68000: the Plus retires ~783k
    // instructions per emulated second (~0.78 MIPS, slightly above the ~0.7
    // MIPS of real hardware).  Calibrated against MusicWorks 0.42: its
    // VBL-locked synthesis engine writes 370 samples per two frames and keeps
    // up on real hardware; at CPI 12 it misses that budget by ~9% and its own
    // buffer content glitches, at CPI <= 11 it locks cleanly.  CPI 10 rather
    // than the threshold-exact 11 buys margin for CPU-hungrier guests.
    object_emit_child(e, "scheduler", &scheduler_class, &(scheduler_params_t){.frequency = m->freq, .cpi = 10});
    // The CPU after the scheduler, which it attaches itself to.  The profile is the source of truth for the CPU model,
    // as it is for the clock: every compact profile declares a 68000.
    object_emit_child(e, "cpu", cpu_class_for(m->cpu_model),
                      &(cpu_params_t){.model = m->cpu_model, .fpu = cpu_has_fpu(m->cpu_model)});
    object_emit_child(e, "interrupt_router", &irq_router_class, NULL);
    // The RTC with the configuration's parameter-memory records over its
    // factory content (config_seed.h)
    rtc_params_t rtc = {
        .extended = !board->rtc_20byte, .defaults = m->pram, .seeded = true, .seconds = machine_desc_clock(p->desc)};
    mac_pram_seed(m, p->desc, p->slots, &rtc.seed);
    object_emit_child(e, "rtc", &rtc_class, &rtc);
    // SCC PCLK is the board's (compact_board_t.scc_pclk_hz).  RTxC is the
    // 3.672 MHz SCC clock the PALs and the BBU generate, on both channels:
    // Apple, Guide to the Macintosh Family Hardware, 2nd ed., p. 111 and
    // ch. 10; Inside Macintosh III, ch. 2.  The serial driver's baud300 = 380
    // and baud600 = 189 time constants are the ones that clock gives (Inside
    // Macintosh II, Serial Drivers).
    object_emit_child(e, "serial", &scc_class,
                      &(scc_params_t){.pclk_hz = board->scc_pclk_hz, .rtxc_hz = MAC_SCC_CLOCK_HZ});
    // 7.8336 MHz / 783.36 kHz = exactly 10.  VIA PA3's input is held LOW.
    // (PA3 is an output here: vSndPg2 on the PAL boards, vSync on the BBU;
    // the SCC's W/REQ is PA7, vSCCWrReq -- Guide 2e, Table 4-2.)
    object_emit_child(e, "via1", &via_class,
                      &(via_params_t){
                          .freq_factor = via_freq_factor_for_clock(m->freq), .strap_low = {0x08, 0}
    });
    object_emit_child(e, "board", &compact_board_class, &(compact_board_params_t){.bbu = board->bbu});
    // The BBU boards' ADB transceiver behind the VIA shift register and
    // PB3-PB5, as on the SE/30 (Guide 2e, ch. 8): keyboard and mouse are its
    // devices.
    if (board->bbu)
        object_emit_with(e, "adb_transceiver", &adb_transceiver_class, &machine_adb_build_ops, 0, NULL);
    if (board->has_scsi)
        object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                         &(machine_scsi_params_t){.ncr5380 = true});
    // board->floppy_chip is the board's controller chip; the slot table's
    // kinds are the drive in each position.  They are different facts: the
    // IWM drives 400K/800K GCR drives, the SWIM the 1.4 MB SuperDrive too.
    int drives = p->floppies;
    object_emit_child(e, "floppy", floppy_class_for(board->floppy_chip),
                      &(floppy_params_t){.type = board->floppy_chip, .n_drives = drives});
    machine_serial_children(e);
}

// The board's wiring among its devices: the board's peers and the chip each
// aperture decodes, the VIA's ports and interrupt, the SCC's interrupt, the
// RTC on PB0-PB2, the keyboard and mouse (or the ADB transceiver) on the VIA
// and SCC, the BBU's SCSI interrupt, and the machine's AppleTalk connection
// and ImageWriter on the SCC.
static void compact_vbl(void *rx, uint32_t word);

static void compact_connect(struct object *self, config_t *cfg) {
    // The family keeps no state of its own -- the board's is the board
    // object's, and what the board drives it reaches through the peers named
    // here
    cfg->debugger = debug_init();
    const compact_board_t *board = compact_board(cfg);
    compact_state_t *st = machine_built_child(cfg, self, "board");
    st->via1 = machine_built_child(cfg, self, "via1");
    st->scc = machine_built_child(cfg, self, "serial");
    st->rtc = machine_built_child(cfg, self, "rtc");
    st->adb = machine_built_child(cfg, self, "adb_transceiver");
    st->scsi = machine_built_child(cfg, self, "scsi");
    st->floppy = machine_built_child(cfg, self, "floppy");
    st->via_decode.chip = st->via1;
    st->scc_decode.chip = st->scc;
    st->scsi_decode.chip = st->scsi;
    st->floppy_decode.chip = st->floppy;
    // The BBU boards with two internal drives gate /ENBL1 with PA4: the
    // floppy reads the board's drive-select line (low, PA4 undriven, is the
    // lower drive; a restore's board block replaces the level)
    if (board->bbu && board->drive_select)
        *floppy_drive_sel_in(st->floppy) = &st->drive_sel;

    // Every VIA pin is pulled up: an undriven pin reads high
    port8_connect(via_port(st->via1, 0), compact_via_pa, st, 0xFF);
    port8_connect(via_port(st->via1, 1), compact_via_pb, st, 0xFF);
    line_connect(via_irq(st->via1), compact_via_irq, cfg, NULL);
    line_connect(scc_irq(st->scc), compact_scc_irq, cfg, NULL);
    // The RTC's data line rides VIA PB0, its 1 Hz output CA2
    machine_connect_rtc_via1(st->rtc, st->via1);
    // The BBU boards connect nothing to the shift register's output: adb.c
    // reads the shift register itself at each port-B ST transition
    // (glue.h).  The PAL boards' keyboard is on both ends of it; the mouse's
    // X1/Y1 are the SCC's DCD inputs, X2/Y2 and the button VIA PB4/PB5/PB3.
    if (board->bbu)
        machine_connect_adb_via1(st->adb, st->via1);
    else {
        pulse_connect(via_sr_out(st->via1), compact_via_shift_out, st);
        pulse_connect(keyboard_data(st->keyboard), via_sr_in, st->via1);
        line_connect(mouse_x1(st->mouse), scc_dcd_in, scc_port_rx(st->scc, 0), NULL);
        line_connect(mouse_y1(st->mouse), scc_dcd_in, scc_port_rx(st->scc, 1), NULL);
        via_connect_pin(mouse_x2(st->mouse), st->via1, 1, 4);
        via_connect_pin(mouse_y2(st->mouse), st->via1, 1, 5);
        via_connect_pin(mouse_sw(st->mouse), st->via1, 1, 3);
    }
    // The BBU boards route the 5380's IRQ to /IPL0 behind the PB6 mask; the
    // Plus leaves it unconnected (polled, interrupt-less).
    if (board->bbu && board->has_scsi) {
        line_connect_watched(cfg, ncr5380_irq_line(st->scsi), compact_scsi_irq, st, &st->scsi_irq,
                             "5380 /IRQ -> the board's copy");
        st->scsi_irq = line_get(ncr5380_irq_line(st->scsi)); // the board's copy
    }

    // The frame tick: the VBL, the sound DMA phase and the disk-speed PWM
    pulse_connect(scheduler_frame(cfg->scheduler), compact_vbl, st);

    // The AppleTalk link and the ImageWriter on the SCC
    machine_serial_connect(cfg, self, st->scc, false);

    // Initialise IRQ/IPL only for cold boot; on restore, devices already
    // re-assert.
    machine_irq_cold_reset(cfg);
}

static const object_build_ops_t compact_family = {.children = compact_children, .connect = compact_connect};

// ============================================================
// VIA / SCC callbacks
// ============================================================

// Family interrupt routing: set/clear one COMPACT_IRQ_* source bit and
// re-derive the CPU IPL -- the same (cfg, source, active) shape as
// m68k_board_update_ipl.
static void compact_update_ipl(config_t *cfg, int source, bool active) {
    uint32_t old_irq = cfg->irq_router->irq;
    int old_ipl = cfg->cpu ? cpu_get_ipl(cfg->cpu) : 0;

    // Guide to the Macintosh Family Hardware, chapter 3:
    // The interrupt request line from the VIA goes to the PALs,
    // which can assert an interrupt to the processor on line /IPL0.
    // The PALs also monitor interrupt line /IPL1,
    // and deassert /IPL0 whenever /IPL1 is asserted.
    // (The BBU does the same, with the SCSI IRQ joining the VIA on /IPL0.)

    // The SCC on /IPL1 wins over the VIA on /IPL0, exactly as the quote
    // above describes (compact_irq_routes).
    int new_ipl = machine_irq_update(cfg, compact_irq_routes, source, active);

    LOG(3, "compact_update_ipl: source=%d active=%d irq:%u->%u ipl:%d->%d", source, active ? 1 : 0, old_irq,
        cfg->irq_router->irq, old_ipl, new_ipl);
}

// VIA port A: the screen and sound buffers, the drives' SEL line, the
// volume and, by board generation, the overlay or drive select (Guide 2e,
// Tables 4-2, 4-3 and 4-12).
static void compact_via_pa(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    compact_state_t *st = context;
    const compact_board_t *board = compact_board(st->cfg);
    bool bbu = board->bbu;
    // PA6 vPage2: 0 = alternate screen buffer, 1 = main
    compact_video_select(st->video, (output >> 6) & 1);
    // PA5 vHeadSel: the drives' SEL line
    floppy_set_sel_signal(st->floppy, (output & 0x20) != 0);
    // `output` is the pins' level: every pin is pulled up, so an undriven
    // one reads 1
    if (!bbu)
        // PAL: PA4 is vOverlay, so undriven means overlay ON
        m68k_board_overlay_set_line(&st->overlay, (output & 0x10) != 0);
    else if (board->drive_select)
        // BBU: PA4 vDriveSel picks the lower (1) or the upper (0) internal
        // drive for /ENBL1; undriven reads as lower.
        line_set(&st->drive_sel, !(output & 0x10));
    // PA3: vSndPg2 on the PAL boards (0 = the alternate sound buffer); vSync
    // on the BBU (not modelled), which has no alternate sound buffer, so the
    // main one always plays.
    if (!bbu)
        sound_use_buffer(st->sound, (output >> 3) & 1);
    // PA0-PA2: the sound volume
    sound_volume(st->sound, output & 7);
}

// VIA port B: the RTC, the sound enable and, on the BBU, the ADB state lines
// and the SCSI interrupt mask.
static void compact_via_pb(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    compact_state_t *st = context;
    bool bbu = compact_board(st->cfg)->bbu;
    // BBU PB4/PB5: the ADB state lines ST0/ST1 -> the transceiver.  (PB3,
    // vFDBInt, is its interrupt input.)
    if (bbu)
        adb_xcvr_port_b_output(st->adb, output);
    // PB0-PB2: RTC enable, clock and data
    rtc_via1_pb_output(st->rtc, output);
    // BBU PB6 vH4: the SCSI interrupt mask
    if (bbu)
        compact_scsi_irq_update(st);
    // PB7 vSndEnb: 0 = sound enabled
    sound_enable(st->sound, (output & 0x80) == 0);
}

// PAL-board VIA shift-out: the keyboard's command byte
static void compact_via_shift_out(void *context, uint32_t byte) {
    compact_state_t *st = context;
    keyboard_input(st->keyboard, (uint8_t)byte);
}

// VIA IRQ callback: the VIA drives the router's bit 0
static void compact_via_irq(void *context, bool active) {
    compact_update_ipl((config_t *)context, COMPACT_IRQ_VIA, active);
}

// SCC IRQ callback: the SCC drives the router's bit 1
static void compact_scc_irq(void *context, bool active) {
    compact_update_ipl((config_t *)context, COMPACT_IRQ_SCC, active);
}

// ============================================================
// Disk-speed PWM (the 128K and 512K)
// ============================================================

// The pulse-width generator counts its 6-bit sample through a 63-state
// shift-register sequence, so a sample's duty is its distance along that
// sequence, not its binary value.  The sequence (next = x >> 1, with bit 5
// fed from bit 0 XOR bit 1) and its zero point $0B (the sample the 64 KB ROM
// writes for its highest speed value) are read from the ROM's own encoder.
#define COMPACT_PWM_ORIGIN 0x0B
#define COMPACT_PWM_STATES 63
// The single-sided drive's speed law: duty position 0 spins it at 700 rpm and
// each of the 40 positions below that takes 10 rpm off.  Not a documented
// figure -- the drive's response is in no Apple document in evidence -- but a
// linear law spanning the five 394-590 rpm zones, which is all the ROM's
// calibration (it measures /TACH at two settings and interpolates) assumes.
#define COMPACT_PWM_RPM_TOP  700.0
#define COMPACT_PWM_RPM_STEP 10.0

// Steps from COMPACT_PWM_ORIGIN to each 6-bit sample (-1: not in the sequence)
static int compact_pwm_position(uint8_t sample) {
    static int8_t pos[64];
    static bool built = false;
    if (!built) {
        memset(pos, -1, sizeof pos);
        uint8_t x = COMPACT_PWM_ORIGIN;
        for (int i = 0; i < COMPACT_PWM_STATES; i++) {
            if (pos[x] < 0)
                pos[x] = (int8_t)i;
            x = (uint8_t)((x >> 1) | (((x ^ (x >> 1)) & 1) << 5)); // the shift-register step
        }
        built = true;
    }
    return pos[sample & 0x3F];
}

// The spindle speed the disk-speed samples in the sound buffer command: the
// mean duty position over the buffer, through the drive's speed law.  The
// low byte of each sound-buffer word is the disk-speed sample (Guide 2e,
// ch. 2); this reads the main buffer whichever one vSndPg2 selects.
static double compact_pwm_rpm(compact_state_t *st) {
    unsigned words;
    const uint8_t *buf = sound_main_buffer(st->sound, &words);
    if (!buf)
        return 0;
    int sum = 0, n = 0;
    for (unsigned i = 0; i < words; i++) {
        int pos = compact_pwm_position(buf[2 * i + 1]); // the word's low byte
        if (pos >= 0) {
            sum += pos;
            n++;
        }
    }
    if (n == 0)
        return 0;
    return COMPACT_PWM_RPM_TOP - COMPACT_PWM_RPM_STEP * ((double)sum / n);
}

// ============================================================
// VBL trigger
// ============================================================

// The frame tick (scheduler_frame), connected to the board: the vertical
// blanking interval.
static void compact_vbl(void *rx, uint32_t word) {
    (void)word;
    compact_state_t *st = rx;

    // Assert then deassert VIA CA1 to signal VBL to the CPU
    via_pulse_c(st->via1, 0, 0); // VBL: CA1 low then high

    // Advance the sound DMA phase
    sound_vbl(st->sound);

    // A 400K single-sided drive has no speed control of its own: the board's
    // disk-speed PWM sets its spindle, re-read once a frame
    if (compact_board(st->cfg)->pwm_disk_speed)
        floppy_set_pwm_rpm(st->floppy, compact_pwm_rpm(st));
}

// ============================================================
// Machine descriptors
// ============================================================

// The built-in 9" screen: one monitor, nothing to choose.
static bool compact_monitor_at(size_t i, const char **id, const char **monitor) {
    if (i != 0)
        return false;
    *id = "compact_9in";
    *monitor = "compact_9in";
    return true;
}

static const builtin_video_desc_t compact_builtin_video = {
    .detail = "512 \xc3\x97 342, 1-bit",
    .monitor_at = compact_monitor_at,
    .default_monitor = "compact_9in",
};

// --- Board descriptors -----------------------------------------------------

// 128K, 512K: PALs, IWM, no SCSI, the 400K drive on the disk-speed PWM, the 20-byte RTC
static const compact_board_t compact_board_pal = {.bbu = false,
                                                  .has_scsi = false,
                                                  .floppy_chip = FLOPPY_TYPE_IWM,
                                                  .pwm_disk_speed = true,
                                                  .floppy_base = 0xD00000,
                                                  .rtc_20byte = true,
                                                  .scc_pclk_hz = MAC_SCC_CLOCK_HZ};
// 512K enhanced: the same board with the Plus's 800K drive, which regulates
// its own speed.  It carries the Plus ROM, but the 512K board repeats the
// ROM without the Plus's A17 hole, which is how that ROM finds no SCSI.
static const compact_board_t compact_board_512ke = {.bbu = false,
                                                    .has_scsi = false,
                                                    .floppy_chip = FLOPPY_TYPE_IWM,
                                                    .floppy_base = 0xD00000,
                                                    .scc_pclk_hz = MAC_SCC_CLOCK_HZ};
// Plus: PALs, IWM, the 5380
static const compact_board_t compact_board_plus = {.bbu = false,
                                                   .has_scsi = true,
                                                   .floppy_chip = FLOPPY_TYPE_IWM,
                                                   .rom_a17_hole = true,
                                                   .floppy_base = 0xC00000,
                                                   .scc_pclk_hz = MAC_SCC_CLOCK_HZ};
// SE: BBU, IWM, the 5380, two internal drives
static const compact_board_t compact_board_se = {.bbu = true,
                                                 .has_scsi = true,
                                                 .floppy_chip = FLOPPY_TYPE_IWM,
                                                 .drive_select = true,
                                                 .scc_pclk_hz = MAC_SCC_CLOCK_HZ};
// SE FDHD: BBU, SWIM, the 5380, two internal drives
static const compact_board_t compact_board_sefdhd = {.bbu = true,
                                                     .has_scsi = true,
                                                     .floppy_chip = FLOPPY_TYPE_SWIM,
                                                     .drive_select = true,
                                                     .scc_pclk_hz = MAC_SCC_CLOCK_HZ};
// Classic: BBU, SWIM, the 5380, one internal drive and the external port
static const compact_board_t compact_board_classic = {
    .bbu = true, .has_scsi = true, .floppy_chip = FLOPPY_TYPE_SWIM, .scc_pclk_hz = 7833600};

// --- Shared configuration tables ---------------------------------------------

// The SIMM machines (Plus, SE) and the Classic's on-board 1 MB plus its
// expansion card: 1, 2, 2.5 and 4 MB -- 2.5 MB valid on all.
static const uint32_t compact_ram_options_simm_kb[] = {1024, 2048, 2560, 4096, 0};

// The compact SCSI port: no internal bay on the Plus (its one SCSI bus is the
// DB-25 on the back, so every device is "External"), an internal bay on the
// SE and Classic.  The Plus ROM keeps no startup-device record in parameter
// memory, so its bus cannot hold the startup device (no "Start up from"); the
// SE and Classic ROMs do (GetDefaultStartup, Inside Macintosh, vol. V,
// ch. 19), and their bus is mac_storage_scsi_hd_bay's.
static const storage_bus_decl_t plus_storage[] = {
    MAC_SCSI_BUS_STARTUP("machine.scsi.bus", "SCSI", NULL, true, false),
    {0},
};

// --- Profile fields every compact model shares --------------------------------

// The 7.8336 MHz MC68000 (the Plus's actual clock), no MMU, a 24-bit address
// space, the SCC's AppleTalk port, the built-in 9" screen, the Plus's PRAM
// defaults and this family.  Only fields no model overrides belong here
// (an override would trip -Woverride-init).
#define COMPACT_PROFILE_COMMON                                                                                         \
    .cpu_model = 68000, .freq = 7833600, .mmu_kind = MMU_NONE, .address_bits = 24, .appletalk = true,                  \
    .builtin_video = &compact_builtin_video, .pram = &pram_defaults_plus, .family = &compact_family

// The SCSI models' default devices: a hard disk at ID 0 and an external
// CD-ROM drive at ID 3 -- Apple's CD-ROM driver runs on the Plus.  The bus
// declaration itself (.storage) differs between the Plus and the BBU boards.
#define COMPACT_SCSI_COMMON                                                                                            \
    .default_storage = mac_default_storage_hd0_cd3, .cdrom_drive = &scsi_cd_drive_applecd_sc_plus

// --- Macintosh Plus ----------------------------------------------------------

// The external drive was an option, not factory equipment; a stock Plus here
// keeps one, as it always has, and the user may remove it.
static const floppy_slot_t plus_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_800K, "External floppy drive", false);

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t plus_roms[] = {
    {"4d1eeae1", 0}, // Macintosh Plus (Rev 2, Lonely Heifers)
    {"4d1eeee1", 0}, // Macintosh Plus (Rev 1, Lonely Hearts)
    {"4d1f8172", 0}, // Macintosh Plus (Rev 3, Loud Harmonicas)
    {NULL,       0},
};

const hw_profile_t machine_plus = {
    .name = "Macintosh Plus",
    .id = "plus",
    .menu_family = "Compact Macs",
    .menu_order = 3,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x400000, // 4 MB
    .ram_max = 0x400000, // 4 MB max
    .rom_size = 0x020000, // 128 KB
    .roms = plus_roms,
    .ram_options = compact_ram_options_simm_kb,
    .floppy_slots = plus_floppy_slots,
    .storage = plus_storage,
    COMPACT_SCSI_COMMON,
    .board = &compact_board_plus, // single VIA, no ADB, no NuBus
};

// --- Macintosh 128K and 512K -------------------------------------------------

// Soldered DRAM: one size each (Guide 2e, ch. 5).
static const uint32_t mac128k_ram_options_kb[] = {128, 0};
static const uint32_t mac512k_ram_options_kb[] = {512, 0};

// The single-sided 400K drive inside, and the optional external one.
static const floppy_slot_t mac400k_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_400K, "External floppy drive", true);

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t mac128k_roms[] = {
    {"28ba4e50", 1}, // Macintosh-512k ROM
    {"28ba61ce", 0}, // Macintosh-128k ROM
    {NULL,       0},
};

// No SCSI on the 128K, 512K and 512K enhanced: no storage bus, no CD-ROM drive
const hw_profile_t machine_mac128k = {
    .name = "Macintosh 128K",
    .id = "mac128k",
    .menu_family = "Compact Macs",
    .menu_order = 1,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x020000, // 128 KB
    .ram_max = 0x020000,
    .rom_size = 0x010000, // 64 KB
    .roms = mac128k_roms,
    .ram_options = mac128k_ram_options_kb,
    .floppy_slots = mac400k_floppy_slots,
    .board = &compact_board_pal,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t mac512k_roms[] = {
    {"28ba4e50", 0}, // Macintosh-512k ROM
    {"28ba61ce", 1}, // Macintosh-128k ROM
    {NULL,       0},
};

const hw_profile_t machine_mac512k = {
    .name = "Macintosh 512K",
    .id = "mac512k",
    .menu_family = "Compact Macs",
    .menu_order = 2,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x080000, // 512 KB
    .ram_max = 0x080000,
    .rom_size = 0x010000, // 64 KB
    .roms = mac512k_roms,
    .ram_options = mac512k_ram_options_kb,
    .floppy_slots = mac400k_floppy_slots,
    .board = &compact_board_pal,
};

// --- Macintosh 512K enhanced -------------------------------------------------

// "The ROM and disk drive in the Macintosh 512K enhanced computer are the same
// as those used in the Macintosh Plus" (Guide 2e, ch. 1): the 800K drive.
// Unlike the Plus's, the external position ships empty.
static const floppy_slot_t mac512ke_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_800K, "External floppy drive", true);

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t mac512ke_roms[] = {
    {"4d1eeae1", 1}, // Macintosh Plus (Rev 2, Lonely Heifers)
    {"4d1eeee1", 1}, // Macintosh Plus (Rev 1, Lonely Hearts)
    {"4d1f8172", 1}, // Macintosh Plus (Rev 3, Loud Harmonicas)
    {NULL,       0},
};

const hw_profile_t machine_mac512ke = {
    .name = "Macintosh 512K enhanced",
    .id = "mac512ke",
    .menu_family = "Compact Macs",
    .menu_order = 4,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x080000, // 512 KB
    .ram_max = 0x080000,
    .rom_size = 0x020000, // 128 KB, the Plus ROM
    .roms = mac512ke_roms,
    .ram_options = mac512k_ram_options_kb,
    .floppy_slots = mac512ke_floppy_slots,
    .board = &compact_board_512ke,
};

// --- Macintosh SE, SE FDHD and Classic --------------------------------------

// The SE's two internal 800K drives, lower and upper (the upper one optional:
// the other factory configuration put a hard disk there).
static const floppy_slot_t se_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_800K, "Second internal floppy drive", false);

// The SE FDHD's: the same pair of SuperDrives.  (mac_floppy_slots_2int is
// this table with the second bay shipping empty, as on the IIx and IIfx.)
static const floppy_slot_t sefdhd_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_HD, "Second internal floppy drive", false);

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t se_roms[] = {
    {"b2e362a8", 0}, // Mac SE ROM
    {NULL,       0},
};

const hw_profile_t machine_se = {
    .name = "Macintosh SE",
    .id = "se",
    .menu_family = "Compact Macs",
    .menu_order = 5,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x400000, // 4 MB
    .ram_max = 0x400000,
    .rom_size = 0x040000, // 256 KB
    .roms = se_roms,
    .ram_options = compact_ram_options_simm_kb,
    .floppy_slots = se_floppy_slots,
    .storage = mac_storage_scsi_hd_bay,
    COMPACT_SCSI_COMMON,
    .board = &compact_board_se,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t sefdhd_roms[] = {
    {"b306e171", 0}, // Mac SE FDHD ROM
    {NULL,       0},
};

const hw_profile_t machine_sefdhd = {
    .name = "Macintosh SE FDHD",
    .id = "sefdhd",
    .menu_family = "Compact Macs",
    .menu_order = 7,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x400000, // 4 MB
    .ram_max = 0x400000,
    .rom_size = 0x040000, // 256 KB
    .roms = sefdhd_roms,
    .ram_options = compact_ram_options_simm_kb,
    .floppy_slots = sefdhd_floppy_slots,
    .storage = mac_storage_scsi_hd_bay,
    COMPACT_SCSI_COMMON,
    .board = &compact_board_sefdhd,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t classic_roms[] = {
    {"a49f9914", 0}, // Macintosh Classic ROM
    {NULL,       0},
};

const hw_profile_t machine_classic = {
    .name = "Macintosh Classic",
    .id = "classic",
    .menu_family = "Compact Macs",
    .menu_order = 8,
    COMPACT_PROFILE_COMMON,
    .ram_default = 0x400000, // 4 MB
    .ram_max = 0x400000,
    .rom_size = 0x080000, // 512 KB, the ROM disk in its upper half
    .roms = classic_roms,
    .ram_options = compact_ram_options_simm_kb,
    .floppy_slots = mac_floppy_slots_ext,
    .storage = mac_storage_scsi_hd_bay,
    COMPACT_SCSI_COMMON,
    .board = &compact_board_classic,
};
