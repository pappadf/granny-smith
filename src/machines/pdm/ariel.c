// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ariel.c
// PDM onboard video: the Sonora-model control registers AMIC implements at
// $50F28000 (mode/depth/sense), the Ariel II CLUT/DAC at $50F24000, and the
// scanout presentation over the framebuffer in ordinary DRAM.
//
// There is no VRAM and no scan-base register on this board: HMCMerge forces
// the framebuffer allocation to physical 0 ("HMC Requirement") and the
// HMC/AMIC fetch engine reads the low bank directly, so the display
// descriptor's `bits` points at host RAM offset 0 — always inside the
// soldered bank, which the HMC never relocates, so the window is
// host-contiguous on every model.  Geometry derives entirely from the mode
// and depth registers; the CLUT is the Ariel register file amic.c already
// dispatches here.
//
// Register truth: Apple, "Power Macintosh Computers" Developer Note (1994)
// §2 "Data Path Chips"/Table 3-10 and the shipping ROM's Sonora driver
// (`.Display_Video_Apple_Sonora`), whose access idioms (blank-during-
// mode-change, WaitVSync-gated CLUT streams, the V8-convention reduced-depth
// palette window) this model serves.

#include "description.h"
#include "pdm.h"

#include "display_class.h" // display_role_ops_t
#include "log.h"
#include "machine_build.h"
#include "monitor_catalog.h"
#include "pdm_gamma.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("video");

// Monitor sense lines (the HDI-45 carries three open-collector lines A/B/C
// with 10k pull-ups; a dumb monitor hard-wires a subset to ground and the
// readback nibble reflects wired-AND(drive, strap)).  The default monitor
// is the 14" AppleColor Hi-Res: sense code 6 = A,B floating high, C
// grounded.  SonoraVdSenseRg drive nibble: bit n = 0 drives line n low, 1
// releases it ($07 = tristate); readback bits 6:4 = lines A,B,C.
//
// The strap is per-machine (pdm.h), so the built-in port can also be left
// UNCONNECTED — code 7 grounds nothing, and the ROM's extended-sense walk
// then reads all-ones and turns built-in video off entirely.

// The straps this model can present.  Restricted to the eight 3-bit codes
// on purpose: the monitors Apple distinguished with the EXTENDED sense walk
// (VGA, GoldFish) need per-line strapping this model does not carry.
//
// Each monitor's CRT response is the inverse of the gamma table the ROM's
// driver loads for it -- measured, not assumed: booting System 7.5 on each
// strap and comparing every on-screen palette index with Apple's palette, the
// CLUT matched these tables at every sample, with no error.  The 13" RGB and
// the colour Portrait get "Mac Std Gamma", the 12" RGB "Mac RGB Gamma", and
// the monochrome Portrait (whose driver runs the screen as a gray ramp)
// "Mac Gray Gamma".  A monitor's response is physical: it stays fixed when
// software loads another table (the Monitors control panel), as on a real CRT.
const pdm_monitor_kind_t pdm_monitors[] = {
    {"hires",          "13in_rgb",            0x6u,           pdm_crt_std },
    {"portrait",       "15in_portrait",       0x1u,           pdm_crt_gray},
    {"portrait_color", "15in_portrait_color", 0x5u,           pdm_crt_std },
    {"rubik",          "12in_rgb",            0x2u,           pdm_crt_rgb },
    {"none",           "none",                PDM_SENSE_NONE, NULL        },
    {NULL,             NULL,                  0,              NULL        },
};

// hw_profile_t.builtin_video (machine_profile.h).  Two thin adapters over
// pdm_monitors so the machine registry can publish and validate this port
// without reaching into this family: the sense strap stays here.
static bool pdm_builtin_monitor_at(size_t i, const char **id, const char **monitor) {
    size_t n = 0;
    for (const pdm_monitor_kind_t *m = pdm_monitors; m->id; m++, n++) {
        if (n == i) {
            *id = m->id;
            *monitor = m->monitor;
            return true;
        }
    }
    return false;
}

static bool pdm_builtin_monitor_sense(const char *id, uint8_t *out_sense) {
    const pdm_monitor_kind_t *m = pdm_monitor_lookup(id);
    if (!m)
        return false;
    *out_sense = m->sense;
    return true;
}

const builtin_video_desc_t pdm_builtin_video = {
    .detail = "Ariel II",
    .monitor_at = pdm_builtin_monitor_at,
    .monitor_sense = pdm_builtin_monitor_sense,
    .default_monitor = "13in_rgb",
};

// Look a strap up by config token; NULL when the name is not one of ours.
const pdm_monitor_kind_t *pdm_monitor_lookup(const char *id) {
    if (!id || !*id)
        return NULL;
    for (const pdm_monitor_kind_t *m = pdm_monitors; m->id; m++)
        if (strcmp(m->id, id) == 0)
            return m;
    return NULL;
}

// Largest raster any reachable mode scans out, which sizes the blank buffer.
// Portrait (640x870) at 16 bpp is the maximum, not Hi-Res/VGA: 640x480x2 left
// the buffer 499,200 bytes short of the raster the descriptor advertised in
// Portrait mode, and the clamped memset did not shorten the descriptor, so a
// blanked Portrait screen was read past the end of the allocation by every
// consumer.  GoldFish 832x624x2 = 1,038,336 also fits under
// this.
#define PDM_VIDEO_MAX_BYTES (640u * 870u * 2u)

// Timing-set geometry per monitor code (Developer Note Table 3-10; the shared
// Sonora table, runtime/ariel.c).  Codes the PDM sense walk can never select
// (Vail-only 13) are still decoded -- the register accepts any code and the
// raster geometry is what the code means everywhere the Sonora model appears
// -- except the 560-wide 10, which this model has never timed.  $1F "none"
// and unobserved codes select no timing set.
static bool pdm_mode_geometry(uint8_t code, uint32_t *w, uint32_t *h) {
    code &= 0x1Fu;
    return code != 10 && ariel_mode_geometry(code, w, h);
}

// Sonora depth codes 0..4 (the zero-based mode index the driver writes);
// 5-7 read as 8 bpp.
static pixel_format_t pdm_depth_format(uint8_t code) {
    return ariel_depth_format(code, PIXEL_8BPP);
}

// Rebuild the depth-windowed palette view.  At reduced depth the hardware
// feeds the DAC eight index lines with the unused low lines driven HIGH, so
// a pixel value i reads CLUT entry (skip-1) + i*skip with skip =
// 256/2^depth — the V8/Sonora convention the driver programs ($7F white /
// $FF black at 1 bpp).  display.h's renderer indexes clut[pixel], so the
// view materializes that window; 8 bpp is the identity.
//
// A monochrome monitor (the 15" Portrait) has one video input.  The ROM's
// Sonora driver loads its grays into the blue channel only, leaving red and
// green at 0 (measured), so that channel is the one the monitor shows: the
// picture is blue as luminance, not the RGB triple (which drew pure blue,
// S1018-58).
static void pdm_video_refresh_clut(pdm_video_t *v) {
    bool mono = false;
    for (const pdm_monitor_kind_t *m = pdm_monitors; m->id; m++) {
        if (m->sense == v->sense) {
            const monitor_catalog_entry_t *c = monitor_catalog_find(m->monitor);
            mono = c && c->grays;
            break;
        }
    }
    ariel_refresh_view(&v->amic->ariel, &v->display, v->clut_view, mono ? 2 : ARIEL_COLOUR);
}

// Re-derive the whole descriptor from the register file.  Called on reset,
// on the first read after a load or a build, and on every mode/depth register
// write — all rare, so this recomputes coarsely and marks everything dirty.
void pdm_video_update(pdm_video_t *v) {
    if (!v->blank)
        return; // no blank raster: the scanout stays live (pdm_video_new)
    const pdm_amic_t *a = v->amic;

    uint32_t w = 640, h = 480;
    bool timed = pdm_mode_geometry(a->vid_mode, &w, &h);
    pixel_format_t f = pdm_depth_format(a->vid_depth);
    v->display.format = f;
    v->display.par_w = 0;
    v->display.par_h = 0;
    // The attached monitor's response, at every depth: at 16 bpp the CLUT is
    // bypassed and the raw pixel reaches the CRT uncorrected, which is what
    // the monitor then shows.
    const uint8_t(*response)[256] = NULL;
    for (const pdm_monitor_kind_t *m = pdm_monitors; m->id; m++)
        if (m->sense == v->sense)
            response = m->crt_response;
    if (v->display.crt_response != response) {
        v->display.crt_response = response;
        v->display.response_dirty = true;
    }
    uint32_t stride = w * display_bpp(f) / 8u;

    // The blank bit stops syncs; the monitor shows black.  Presenting a
    // black stub keeps guest RAM untouched (the real framebuffer bytes are
    // live guest memory — blanking must never write them).  A mode code
    // with no timing set behaves the same: nothing is being scanned.
    //
    // The scan base is selected by HMC serial-config bit 33 (there is no
    // framebuffer-base register): set = physical 0, the ROM's and Mac OS's
    // constant state; clear = $100000, the base MkLinux (VPDM_PHYSADDR) and
    // Copland program, both of which keep their vector page at physical 0.
    // Both windows sit inside the soldered bank, which the HMC never
    // relocates — but a machine configured with less RAM than the raster
    // needs has nothing to scan, so the geometry is decided against the
    // store rather than asserted over it.
    bool blanked = (a->vid_mode & 0x80u) || !timed;
    uint32_t base = (v->hmc->cfg_hi & 0x2u) ? 0u : 0x100000u;
    display_set_scanout(&v->display, blanked ? NULL : ram_native_pointer(v->map, 0), memory_ram_size(v->map), base,
                        stride, w, h, v->blank, PDM_VIDEO_MAX_BYTES);

    pdm_video_refresh_clut(v); // no palette at 16 bpp
    v->display.shape_dirty = true;
    v->display.fb_dirty = true;
    v->display.clut_dirty = true;
}

// A build or a load left the descriptor stale: derive it from the registers
// now.
static void video_fresh(pdm_video_t *v) {
    if (!v->stale)
        return;
    v->stale = false;
    pdm_video_update(v);
    v->display.response_dirty = true;
}

static display_t *ariel_fb_resolve(void *owner) {
    return pdm_video_display(owner);
}
static uint64_t ariel_fb_base(void *owner) {
    // The guest physical address of the first displayed byte.  There is no
    // framebuffer-base register on Ariel: the scan window is picked by an HMC
    // serial-config bit and the raster lives in main RAM, which starts at
    // physical 0 -- so Mac OS's window reads 0 here, the same as "blanked".
    pdm_video_t *v = owner;
    if (v->blank)
        video_fresh(v);
    return display_guest_addr(&v->display, ram_native_pointer(v->map, 0), memory_ram_size(v->map), 0);
}

// Built by the engine (machine_build.h): the blank raster and the
// framebuffer node, for the monitor strapped to the port.  Its descriptor is
// derived on first use, once its registers are joined (the AMIC's and the
// board's connect).
static void *video_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    pdm_video_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    v->sense = *(const uint8_t *)params;
    v->map = cfg->memory_map;
    v->blank = calloc(1, PDM_VIDEO_MAX_BYTES);
    if (!v->blank)
        LOG(0, "Ariel: Error: out of memory allocating the blanked raster; the screen stays live while blanked");
    v->stale = true;
    v->fb_node = (display_fb_node_t){.owner = v, .resolve = ariel_fb_resolve, .base = ariel_fb_base};
    v->video_node = display_attach_video_node(&v->fb_node, "Video (Ariel)");
    return v;
}

static void video_destroy(void *state, config_t *cfg) {
    (void)cfg;
    pdm_video_t *v = state;
    display_detach_video_node(v->video_node);
    free(v->blank);
    free(v);
}

// The video's entry: its monitor's sense code
static const param_field_t pdm_video_fields[] = {
    {.name = "sense", .kind = PARAM_UINT, .offset = 0, .size = sizeof(uint8_t)},
};
static const object_build_ops_t video_build = {.fields = pdm_video_fields,
                                               .n_fields = sizeof pdm_video_fields / sizeof pdm_video_fields[0],
                                               .construct = video_construct,
                                               .destroy = video_destroy};

// The scanout as the machine's display (display_role_ops_t).
static display_t *video_role_display(void *self) {
    return pdm_video_display(self);
}
static const display_role_ops_t video_display_role = {.display = video_role_display};

const class_desc_t pdm_video_class = {
    .build = &video_build,
    .params_size = sizeof(uint8_t),
    .name = "pdm_video",
    .role = "display",
    .role_ops = &video_display_role,
    .doc = "The built-in video: Ariel's palette and the AMIC's scanout",
};

void pdm_video_mark_stale(pdm_video_t *v) {
    v->stale = true;
}

display_t *pdm_video_display(pdm_video_t *v) {
    if (!v->blank)
        return NULL;
    video_fresh(v);
    // Nothing plugged into the HDI-45: the machine has no built-in screen
    // to present.  Returning NULL is what lets system_display() fall
    // through to the NuBus primary display, so a seated card becomes the
    // only screen — matching the ROM, which on this strap prunes its own
    // video sResources and never allocates the DRAM framebuffer.
    if (v->sense == PDM_SENSE_NONE)
        return NULL;
    return &v->display;
}

// Every VBL the framebuffer may have been drawn into by the guest (CPU
// writes bypass the renderer), so mark it for re-upload.
void pdm_video_vbl(pdm_video_t *v) {
    if (v->blank)
        v->display.fb_dirty = true;
}

// ============================================================
// Video control ($50F28000)
// ============================================================

uint8_t pdm_video_ctl_read(pdm_amic_t *a, uint32_t off) {
    switch (off) {
    case 0:
        return a->vid_mode;
    case 1:
        return a->vid_depth;
    case 2: {
        // Open-collector wired-AND: a line reads low when the host drives
        // it low OR the monitor straps it to ground; high otherwise.
        uint8_t lines = (uint8_t)(a->vid_sense & 0x07u & a->video->sense);
        return (uint8_t)((a->vid_sense & 0x0Fu) | (lines << 4));
    }
    case 3:
        return a->vid_test;
    case 4:
    case 5:
    case 6:
    case 7:
        return 0; // beam counters: static (nothing reads them on PDM)
    default:
        return 0;
    }
}

void pdm_video_ctl_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    switch (off) {
    case 0:
        a->vid_mode = value;
        LOG(2, "Ariel: video mode = $%02X", value);
        pdm_video_update(a->video);
        break;
    case 1:
        a->vid_depth = value;
        LOG(2, "Ariel: video depth = $%02X", value);
        pdm_video_update(a->video);
        break;
    case 2:
        a->vid_sense = value;
        break;
    case 3:
        a->vid_test = value;
        break;
    default:
        break;
    }
}

// ============================================================
// Ariel II CLUT/DAC ($50F24000)
// ============================================================

// The control register reads back its low seven bits.
uint8_t pdm_ariel_read(pdm_amic_t *a, uint32_t off) {
    return ariel_read(&a->ariel, off, false, 0x7Fu);
}

uint8_t pdm_ariel_peek(pdm_amic_t *a, uint32_t off) {
    return ariel_read(&a->ariel, off, true, 0x7Fu);
}

// Control: the low 3 bits mirror the depth code; the driver always programs
// VdColrReg in the same blanking window, which is where the presentation
// follows the depth from.  Bit 3 = "master mode".
void pdm_ariel_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    if (ariel_write(&a->ariel, off, value) && a->video->blank)
        pdm_video_refresh_clut(a->video);
}
