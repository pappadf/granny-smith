// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// v8_internal.h
// Private state of the V8 family (v8.c) and its built-in video
// (v8_video.c).  Not for use outside src/machines/v8/.

#ifndef GS_MACHINES_V8_V8_INTERNAL_H
#define GS_MACHINES_V8_V8_INTERNAL_H

#include "ariel.h"
#include "board_io.h"
#include "cpuid_page.h"
#include "display.h"
#include "display_class.h"
#include "display_ramdac.h"
#include "m68k_board.h"
#include "m68k_board_overlay.h"
#include "memory.h"
#include "ram_banks.h"
#include "rbv_board.h"
#include "system_internal.h"
#include "v8.h"

#include <stdbool.h>
#include <stdint.h>

struct asc;
struct egret;
struct cuda;
struct rbv;
struct mmu_state;
struct object;

// The built-in video: the Ariel CLUT/DAC at $50F24000 and the scanout over
// VRAM or a DRAM page.  The fields up to `display` are checkpointed, in the
// order v8_video_checkpoint writes them (the Ariel's table first).
typedef struct v8_video {
    ariel_t ariel; // the Ariel register file (runtime/ariel.h)
    uint8_t depth_code; // V8 MonP depth field: 0..4 = 1/2/4/8/16 bpp
    uint8_t mode_code; // Sonora monitor code (video mode register bits 0-3; 0 = from the sense)
    bool blanked; // video switched off: V8 MonP RvVIDOff, Sonora video mode bit 7

    // --- not checkpointed below here ---
    display_t display;
    rgba8_t clut_view[256]; // the palette the current depth addresses
    uint8_t *vram; // VRAM (V8_FB_VRAM), board-owned
    uint32_t vram_size; // its size: the board's, plus the VRAM SIMM where fitted
    uint8_t *blank; // black raster presented while nothing scans
    size_t blank_size;
    uint8_t sense; // monitor sense strapped on the port (7 = none; V8_SENSE_INDEXED_* extended)
    uint32_t width, height; // the raster the sense selects
    display_fb_node_t fb_node;
    struct object *video_node;
} v8_video_t;

// The board (machine.board, class v8_board): the decoder's own state -- the
// overlay, the RAM decode and map select, the I/O island, the built-in video
// and Sonora's register file -- and the chips beside it under the machine
// that it decodes and drives, its peers: the 68k core and the devices the V8
// boards share with the IIsi (the companion, the sound block and the
// pseudo-VIA2 register file, rbv), named by the family root's connect.
typedef struct v8_state {
    config_t *cfg; // the machine the board is (its lifecycle's way back)
    m68k_core_t core;
    rbv_board_devs_t devs;

    m68k_board_overlay_t overlay; // ROM at zero until the first ROM access
    cpuid_page_t cpuid; // Sonora: the CPU ID page at $5FFFF000 (cpuid_page.h)
    board_io_t io; // the I/O island dispatch context
    memory_interface_t io_interface;

    // RAM decode.  Host RAM is laid out [SIMM bank][soldered RAM] so the
    // decode the ROM settles on is host-contiguous; `pcb_lo` holds the
    // soldered RAM's bottom 2 MB when the full 10 MB is SIMM-filled and that
    // half has no address.
    uint32_t simm_size; // installed SIMM bank, bytes (0, 2, 4 or 8 MB)
    uint32_t pcb_size; // soldered RAM, bytes
    uint8_t *simm_host; // host base of the SIMM bank
    uint8_t *pcb_host; // host base of the soldered RAM's addressable part
    uint8_t *pcb_hidden; // the soldered RAM's bottom 2 MB when unaddressable
    uint8_t ram_exp; // the size bits last decoded (V8 Exp register)
    // The map select the board decodes (v8_board_t.map_select): RvDataB bit 3
    // as last written, latched by the board (its block), not read back from
    // the pseudo-VIA2
    bool map32;
    // The decode the RAM space shows (its claim's state): none until the
    // first overlay drop, then the size bits as of the last decode.  Derived,
    // not saved: a restore re-decodes when it drops the overlay.
    bool ram_decoded;
    ram_banks_t ram; // the RAM space's decode (ram_banks.h), from ram_decoded_exp
    uint8_t ram_decoded_exp;

    v8_video_t video;

    // Sonora only (sonora.c): the RAM configuration register lives in
    // ram_exp; the rest of its register file is here.  Field order is the
    // checkpoint format.
    struct {
        uint8_t misc[12]; // $50F26004-$50F2600F: VRAM size, speed, the Ardbeg's extras
        uint8_t vd_mode; // $50F28000: monitor code (bits 0-3), blanking (bit 7)
        uint8_t vd_colr; // $50F28001: frame-buffer depth, 0..4
        uint8_t vd_sense; // $50F28002: the sense lines' output drive (bits 0-2)
    } sonora;
} v8_state_t;

// What one decoder generation of the lineage (v8_chip_kind_t) does its own
// way: the descriptor, the RAM decode and memory map, its extra checkpoint
// block and reset, and how its built-in video is reached.  v8.c holds the
// V8's, sonora.c Sonora's; v8_ops() picks by the board's kind.
typedef struct v8_chip_ops {
    m68k_board_desc_t desc; // ROM window, I/O table, bus-error window
    int (*ram_layout)(struct v8_state *st); // split the RAM and lay out the host buffer
    void (*map_ram_decode)(struct v8_state *st, uint8_t reg); // the RAM space as the decode register sets it
    // The windows the decoded register (ram_decoded_exp) gives the RAM space
    // (ram_banks.h), at most RAM_BANKS_WINDOWS; returns how many.
    int (*ram_windows)(const struct v8_state *st, ram_window_t *w);
    void (*memory_layout_init)(struct v8_state *st); // the memory map, the overlay armed
    void (*bus_reset)(struct v8_state *st); // the decoder's own /RESET half (before the RBV's); optional
    void (*checkpoint)(struct v8_state *st, checkpoint_t *cp); // the decoder's own block, or NULL
    void (*restore)(struct v8_state *st, checkpoint_t *cp);
    uint32_t vram_base; // the frame buffer's bus address
    // Sonora: the video has its own depth and mode registers and scans rows
    // packed at the mode's width; the V8's follows MonP, its row stride fixed
    // by the VRAM fitted.
    bool video_ctl;
    // The decoder answers the PMMU's physical space up to here (0: RAM only).
    uint32_t ram_size_max;
    // The RAM space the decode register lays out (its RAM claim): what a
    // load marks stale, and nothing beyond it (the 24-bit I/O window above
    // the V8's 10 MB is a separate mapping).
    uint32_t ram_space;
} v8_chip_ops_t;

// Decode the RAM space again from the board's decode state (ram_decoded,
// ram_decoded_exp): the chip's windows, or nothing before the first decode.
void v8_ram_apply(struct v8_state *st);

extern const v8_chip_ops_t v8_chip_ops;
extern const v8_chip_ops_t sonora_chip_ops; // sonora.c

static inline const v8_board_t *v8_board(config_t *cfg) {
    return (const v8_board_t *)cfg->machine->board;
}

static inline const v8_chip_ops_t *v8_ops(config_t *cfg) {
    return v8_board(cfg)->kind == V8_KIND_SONORA ? &sonora_chip_ops : &v8_chip_ops;
}

// === v8_video.c ===

// Build the built-in video: allocate VRAM and the blank raster, decode the
// monitor sense, attach the framebuffer node.  `sense` is the configured
// monitor's code for an external port (ignored for a built-in CRT).
int v8_video_init(v8_state_t *st, uint8_t sense);
void v8_video_teardown(v8_state_t *st);
// The descriptor system_display() presents (NULL with no monitor).
display_t *v8_video_display(v8_state_t *st);
// Once per VBL: the guest may have drawn.
void v8_video_vbl(v8_state_t *st);
// The V8 MonP depth field changed (rbv mode callback).
void v8_video_set_depth(v8_state_t *st, int depth_code);
// The video switched off (blank raster) or back on (rbv blank callback,
// Sonora's video mode bit 7).
void v8_video_set_blank(v8_state_t *st, bool blanked);
// /RESET: the video back to its power-on state (depth 0, the raster the
// sense selects, not blanked).
void v8_video_reset(v8_state_t *st);
// The monitor-sense code the V8 latches in MonP bits 3-5.
uint8_t v8_video_sense(v8_state_t *st);
// Ariel register access at $50F24000 + off.
uint8_t v8_ariel_read(v8_state_t *st, uint32_t off);
uint8_t v8_ariel_peek(v8_state_t *st, uint32_t off);
void v8_ariel_write(v8_state_t *st, uint32_t off, uint8_t value);
// Sonora: the monitor code in the video mode register (0 = keep the raster
// the sense selected).
void v8_video_set_mode(v8_state_t *st, uint8_t mode_code);
// Checkpoint the video's plain-data prefix.
void v8_video_checkpoint(v8_state_t *st, checkpoint_t *cp);
void v8_video_restore(v8_state_t *st, checkpoint_t *cp);
// Pure, for the board's check: the video's records at the read position are
// the ones v8_video_checkpoint writes on board `b`, its VRAM at this build's
// size, and they end the block.
bool v8_video_check(const v8_board_t *b, checkpoint_t *cp, const char *path);

#endif // GS_MACHINES_V8_V8_INTERNAL_H
