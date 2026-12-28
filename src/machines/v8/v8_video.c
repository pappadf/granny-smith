// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// v8_video.c
// The V8 family's built-in video: the Ariel CLUT/DAC at $50F24000, the depth
// field of the V8's MonP register, and the scanout presentation over VRAM
// ($50F40000, the V8 and Spice) or a fixed page of main RAM (Eagle's compact
// 512 x 342 screen).
//
// Register truth: Apple, *Macintosh LC Computer* Developer Note (1990),
// "Video" and "VRAM" (pp. 13-15): 256 KB of VRAM runs the 512 x 384 monitor at
// up to 8 bpp and the 640 x 480 one at up to 4 bpp, 512 KB adds 16 bpp and
// 8 bpp; the frame buffer's row stride is fixed by the VRAM fitted (512 bytes
// on 256 KB, 1024 on 512 KB).  The Ariel and its reduced-depth palette window
// are the shared model in runtime/ariel.h.

#include "v8_internal.h"

#include "ariel.h"

#include "display_class.h"
#include "display_timing.h"
#include "log.h"
#include "monitor_catalog.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(v8_board);

// The largest raster any member scans: 640 x 480 at 16 bpp (600 KB) fits
// Sonora's 1 MB VRAM window, which is also what the blank stub must back.
#define V8_VIDEO_MAX_BYTES SONORA_VRAM_WINDOW

// Map a MonP depth code to a packed pixel format (5-7 read as 16 bpp).
static pixel_format_t v8_depth_format(uint8_t code) {
    return ariel_depth_format(code, PIXEL_16BPP_555);
}

// Rebuild the palette the current depth addresses.  A one-gun CRT shows
// luminance; the drivers load equal R/G/B for it, and the green gun is the
// one presented.
static void v8_video_refresh_clut(v8_state_t *st) {
    config_t *cfg = st->cfg;
    v8_video_t *v = &st->video;
    ariel_refresh_view(&v->ariel, &v->display, v->clut_view, v8_board(cfg)->crt_mono ? 1 : ARIEL_COLOUR);
}

// Re-derive the descriptor from the depth and the frame-buffer source.
static void v8_video_update(v8_state_t *st) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    v8_video_t *v = &st->video;
    if (!v->blank)
        return;

    const uint8_t *store = NULL;
    size_t store_size = 0;
    uint32_t offset = 0, stride;
    if (b->fb_source == V8_FB_DRAM) {
        // Eagle: 1 bpp only, the screen at a fixed RAM address, rows packed.
        v->display.format = PIXEL_1BPP_MSB;
        stride = v->width / 8u;
        store = ram_native_pointer(cfg->memory_map, 0);
        store_size = memory_ram_size(cfg->memory_map);
        offset = b->dram_fb < store_size ? b->dram_fb : 0;
        // A machine without enough RAM to reach the address scans the
        // top-of-space image of the soldered RAM (v8.c): the same bytes.
        if (b->dram_fb >= store_size && st->pcb_host) {
            store = st->pcb_host;
            store_size = st->pcb_size;
            offset = st->pcb_size - (V8_RAM_SPACE - V8_RAM_IMAGE) + (b->dram_fb - V8_RAM_IMAGE);
        }
    } else if (v8_ops(cfg)->video_ctl) {
        // Sonora: rows packed at the mode's width (the video driver's
        // row bytes are width x depth / 8 in every mode).
        v->display.format = v8_depth_format(v->depth_code);
        stride = (v->width * display_bpp(v->display.format) + 7u) / 8u;
        store = v->vram;
        store_size = v->vram_size;
    } else {
        v->display.format = v8_depth_format(v->depth_code);
        stride = v->vram_size > 0x40000u ? 1024u : 512u; // fixed by the VRAM fitted
        store = v->vram;
        store_size = v->vram_size;
    }
    bool live = !v->blanked && (b->crt_width || v->sense != 7) && v->width && v->height;
    display_set_scanout(&v->display, live ? store : NULL, store_size, offset, stride, v->width, v->height, v->blank,
                        v->blank_size);
    v8_video_refresh_clut(st);
    v->display.shape_dirty = true;
    display_mark_dirty(&v->display);
}

// framebuffer node: the live descriptor.  Its owner is the board.
static display_t *v8_fb_resolve(void *owner) {
    return v8_video_display((v8_state_t *)owner);
}

// framebuffer node: the guest physical address of the first displayed byte
static uint64_t v8_fb_base(void *owner) {
    v8_state_t *st = owner;
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    if (b->fb_source == V8_FB_DRAM)
        return b->dram_fb;
    return display_guest_addr(&st->video.display, st->video.vram, st->video.vram_size, v8_ops(cfg)->vram_base);
}

// Latch the monitor strap: the raster the port's sense code selects.
static void v8_video_set_sense(v8_state_t *st, uint8_t sense) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    v8_video_t *v = &st->video;
    if (b->crt_width) {
        // A built-in CRT: one raster, one strap.
        v->sense = b->crt_sense;
        v->width = b->crt_width;
        v->height = b->crt_height;
        return;
    }
    if (b->kind == V8_KIND_SONORA) {
        // Sonora drives the five monitors of the LC III's port, two of them
        // by extended sense; the driver then programs the monitor code
        // (v8_video_set_mode).  Nothing connected scans nothing.
        v->sense = sense <= 7u || sense == V8_SENSE_INDEXED_VGA || sense == V8_SENSE_INDEXED_16IN ? sense : 7u;
        static const struct {
            uint8_t sense;
            uint16_t width, height;
        } rasters[] = {
            {1,                     640, 870},
            {2,                     512, 384},
            {6,                     640, 480},
            {V8_SENSE_INDEXED_VGA,  640, 480},
            {V8_SENSE_INDEXED_16IN, 832, 624},
        };
        v->width = 640;
        v->height = 480;
        for (size_t i = 0; i < sizeof rasters / sizeof rasters[0]; i++)
            if (rasters[i].sense == v->sense) {
                v->width = rasters[i].width;
                v->height = rasters[i].height;
            }
        return;
    }
    v->sense = sense & 7u;
    const display_timing_t *t = display_timing_for_sense(v->sense);
    // The V8 decodes the 12" RGB (010) and the 13" RGB (110); nothing
    // connected selects the 512 x 384 timing (LC Developer Note p. 14).
    if (v->sense != 2 && v->sense != 6)
        t = display_timing_for_sense(2);
    v->width = t ? t->width : 512;
    v->height = t ? t->height : 384;
}

// The VRAM a board has: its standard amount, plus the LC III's VRAM SIMM
// when the machine's "vram" option fits it.
static uint32_t v8_video_vram_size(config_t *cfg) {
    const v8_board_t *b = v8_board(cfg);
    const char *opt = b->vram_simm ? machine_desc_option(cfg->desc, "vram") : NULL;
    return b->vram_size + (opt && strcmp(opt, "768k") == 0 ? V8_VRAM_SIMM_SIZE : 0);
}

int v8_video_init(v8_state_t *st, uint8_t sense) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    v8_video_t *v = &st->video;

    v8_video_set_sense(st, sense);
    display_set_monitor(&v->display, builtin_video_monitor(cfg->machine->builtin_video, v->sense));
    if (b->fb_source == V8_FB_VRAM) {
        v->vram_size = v8_video_vram_size(cfg);
        v->vram = calloc(1, v->vram_size);
        v->display.cpu_mem = v->vram; // CPU stores into it are tracked (display.h)
        v->display.cpu_mem_size = v->vram_size;
        if (!v->vram)
            return -ENOMEM;
    }
    v->blank_size = V8_VIDEO_MAX_BYTES;
    v->blank = calloc(1, v->blank_size);
    if (!v->blank)
        return -ENOMEM;
    ramdac_seq_init(&v->ariel.seq, 0);
    display_seed_gray_ramp((rgba8_t *)v->clut_view); // replaced on the first update
    for (int i = 0; i < 256; i++)
        v->ariel.clut[i][0] = v->ariel.clut[i][1] = v->ariel.clut[i][2] = (uint8_t)(255 - i);
    v8_video_update(st);
    display_blank_raster(&v->display);
    LOG(2, "%s video: %ux%u, sense %u, %s", v8_ops(cfg)->desc.chipset, v->width, v->height, v->sense,
        b->fb_source == V8_FB_VRAM ? "VRAM" : "DRAM");
    v->fb_node = (display_fb_node_t){.owner = st, .resolve = v8_fb_resolve, .base = v8_fb_base};
    v->video_node = display_attach_video_node(&v->fb_node, "Video (built-in)");
    return 0;
}

void v8_video_teardown(v8_state_t *st) {
    v8_video_t *v = &st->video;
    display_detach_video_node(v->video_node);
    v->video_node = NULL;
    free(v->vram);
    v->vram = NULL;
    free(v->blank);
    v->blank = NULL;
}

display_t *v8_video_display(v8_state_t *st) {
    if (!st->video.blank || (!v8_board(st->cfg)->crt_width && st->video.sense == 7))
        return NULL;
    return &st->video.display;
}

void v8_video_set_depth(v8_state_t *st, int depth_code) {
    v8_video_t *v = &st->video;
    v->depth_code = (uint8_t)depth_code;
    LOG(2, "V8 video: depth code %d", depth_code);
    v8_video_update(st);
}

void v8_video_set_blank(v8_state_t *st, bool blanked) {
    v8_video_t *v = &st->video;
    if (v->blanked == blanked)
        return;
    v->blanked = blanked;
    LOG(2, "V8 video: %s", blanked ? "off (blanked)" : "on");
    v8_video_update(st);
}

void v8_video_reset(v8_state_t *st) {
    v8_video_t *v = &st->video;
    v->depth_code = 0;
    v->mode_code = 0;
    v->blanked = false;
    v8_video_set_sense(st, v->sense); // the raster the strap selects again
    v8_video_update(st);
}

void v8_video_set_mode(v8_state_t *st, uint8_t mode_code) {
    v8_video_t *v = &st->video;
    // 0 = none written (the sense decides); a code with no timing set is ignored
    if (mode_code == v->mode_code || !ariel_mode_geometry(mode_code, &v->width, &v->height))
        return;
    v->mode_code = mode_code;
    LOG(2, "Sonora video: monitor code %u, %ux%u", mode_code, v->width, v->height);
    v8_video_update(st);
}

uint8_t v8_video_sense(v8_state_t *st) {
    return st->video.sense;
}

uint8_t v8_ariel_read(v8_state_t *st, uint32_t off) {
    return ariel_read(&st->video.ariel, off, false, 0xFF);
}

uint8_t v8_ariel_peek(v8_state_t *st, uint32_t off) {
    return ariel_read(&st->video.ariel, off, true, 0xFF);
}

void v8_ariel_write(v8_state_t *st, uint32_t off, uint8_t value) {
    if (ariel_write(&st->video.ariel, off, value))
        v8_video_refresh_clut(st);
}

// The checkpointed state: the Ariel's table, sequencer, control and key, and
// the V8's own fields, one list for both directions; then the strap the
// machine was built with and the VRAM.
#define V8_VIDEO_CP_FIELDS(OP, cp, v)                                                                                  \
    CP_ARRAY(OP, cp, (v)->ariel.clut);                                                                                 \
    CP_FIELD(OP, cp, (v)->ariel.seq);                                                                                  \
    CP_FIELD(OP, cp, (v)->ariel.ctrl);                                                                                 \
    CP_FIELD(OP, cp, (v)->ariel.key);                                                                                  \
    CP_FIELD(OP, cp, (v)->depth_code);                                                                                 \
    CP_FIELD(OP, cp, (v)->mode_code);                                                                                  \
    CP_FIELD(OP, cp, (v)->blanked)

void v8_video_checkpoint(v8_state_t *st, checkpoint_t *cp) {
    v8_video_t *v = &st->video;
    V8_VIDEO_CP_FIELDS(system_write_checkpoint_data, cp, v);
    system_write_checkpoint_data(cp, &v->sense, 1); // the strap the machine was built with
    if (v->vram)
        system_write_checkpoint_data(cp, v->vram, v->vram_size);
}

bool v8_video_check(const v8_board_t *b, checkpoint_t *cp, const char *path) {
    const v8_video_t *v = NULL;
    // The VRAM's size is the board's, or any where the option can fit the SIMM
    const uint64_t sizes[] = {
        sizeof v->ariel.clut,           sizeof v->ariel.seq, sizeof v->ariel.ctrl, sizeof v->ariel.key,
        sizeof v->depth_code,           sizeof v->mode_code, sizeof v->blanked,    1,
        b->vram_simm ? 0 : b->vram_size};
    uint64_t left = 0;
    size_t n = sizeof sizes / sizeof sizes[0];
    if (!checkpoint_check_record_sizes(cp, path, sizes, b->fb_source == V8_FB_VRAM ? n : n - 1))
        return false;
    if (checkpoint_peek_record_size(cp, &left)) {
        LOG(0, "Error: the checkpoint's block '%s' runs past the video's records", path);
        return false;
    }
    return true;
}

void v8_video_restore(v8_state_t *st, checkpoint_t *cp) {
    v8_video_t *v = &st->video;
    V8_VIDEO_CP_FIELDS(system_read_checkpoint_data, cp, v);
    uint8_t sense = v->sense;
    system_read_checkpoint_data(cp, &sense, 1);
    v8_video_set_sense(st, sense);
    uint8_t mode = v->mode_code; // Sonora: the raster the monitor code selected
    v->mode_code = 0;
    if (mode)
        v8_video_set_mode(st, mode);
    if (v->vram)
        system_read_checkpoint_data(cp, v->vram, v->vram_size);
    v8_video_update(st);
    display_mark_all_dirty(&v->display);
}
