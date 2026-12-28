// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// display_class.c
// See display_class.h.  One framebuffer node, shared by every display source;
// the framebuffer image helpers (checksums, PNG save and compare); and
// machine.screen, the display the user sees.

#include "display_class.h"

#include "card_slots.h"
#include "codec_png.h"
#include "display.h"
#include "host_file.h"
#include "log.h"
#include "machine_profile.h"
#include "object_order.h"
#include "out.h"
#include "system.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static display_fb_node_t *fb_node(struct object *self) {
    return (display_fb_node_t *)object_data(self);
}

static display_t *node_disp(struct object *self) {
    display_fb_node_t *n = fb_node(self);
    return (n && n->resolve) ? n->resolve(n->owner) : NULL;
}

static DEF_GETTER(fb_attr_base) {
    display_fb_node_t *n = fb_node(self);
    return val_uint(4, (n && n->base) ? n->base(n->owner) : 0);
}
static DEF_GETTER(fb_attr_width) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? d->width : 0);
}
static DEF_GETTER(fb_attr_height) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? d->height : 0);
}
static DEF_GETTER(fb_attr_stride) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? d->stride : 0);
}
static DEF_GETTER(fb_attr_depth) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? display_bpp(d->format) : 0);
}
static DEF_GETTER(fb_attr_format) {
    display_t *d = node_disp(self);
    return val_str(d ? display_format_name(d->format) : "");
}
static DEF_GETTER(fb_attr_raw_size) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? (uint64_t)d->stride * d->height : 0);
}

static DEF_GETTER(fb_attr_clut_len) {
    display_t *d = node_disp(self);
    return val_uint(4, d ? d->clut_len : 0);
}

// The pixel aspect ratio (one display pixel's width:height in host units;
// see display.h).  1:1 is square (every Mac); the Lisa 2's 720x364 raster
// reports 2:3 so the frontend can stretch it vertically.  0 in the
// descriptor normalizes to 1 here.
static DEF_GETTER(fb_attr_par_w) {
    display_t *d = node_disp(self);
    return val_uint(4, d && d->par_w ? d->par_w : 1);
}
static DEF_GETTER(fb_attr_par_h) {
    display_t *d = node_disp(self);
    return val_uint(4, d && d->par_h ? d->par_h : 1);
}

display_t *display_fb_object_display(struct object *fb) {
    return object_class(fb) == &display_fb_class ? node_disp(fb) : NULL;
}

static const member_t fb_members[] = {
    {.kind = MK_ATTR,
     .name = "base",
     .doc = "Guest physical address of the first displayed byte (0 when the frame is not in guest memory)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = fb_attr_base}},
    {.kind = MK_ATTR,
     .name = "width",
     .doc = "Active width in pixels",
     .attr = {.type = VK_UINT, .get = fb_attr_width}},
    {.kind = MK_ATTR,
     .name = "height",
     .doc = "Active height in pixels",
     .attr = {.type = VK_UINT, .get = fb_attr_height}},
    {.kind = MK_ATTR,
     .name = "stride",
     .doc = "Row stride in bytes (rowBytes)",
     .attr = {.type = VK_UINT, .get = fb_attr_stride}},
    {.kind = MK_ATTR, .name = "depth", .doc = "Bits per pixel", .attr = {.type = VK_UINT, .get = fb_attr_depth}},
    {.kind = MK_ATTR, .name = "format", .doc = "Pixel encoding", .attr = {.type = VK_STRING, .get = fb_attr_format}},
    {.kind = MK_ATTR,
     .name = "clut_len",
     .doc = "Palette entries the current format uses (0 for a direct format)",
     .attr = {.type = VK_UINT, .get = fb_attr_clut_len}},
    {.kind = MK_ATTR,
     .name = "raw_size",
     .doc = "Active framebuffer size in bytes (stride x height)",
     .attr = {.type = VK_UINT, .get = fb_attr_raw_size}},
    {.kind = MK_ATTR,
     .name = "par_w",
     .flags = M_CAT_ADVANCED,
     .doc = "Pixel aspect ratio numerator (display pixel width; 1 = square)",
     .attr = {.type = VK_UINT, .get = fb_attr_par_w}},
    {.kind = MK_ATTR,
     .name = "par_h",
     .flags = M_CAT_ADVANCED,
     .doc = "Pixel aspect ratio denominator (display pixel height; 1 = square)",
     .attr = {.type = VK_UINT, .get = fb_attr_par_h}},
};

const class_desc_t display_fb_class = {.name = "framebuffer",
                                       .doc = "The framebuffer: base, geometry, depth and pixel format",
                                       .members = fb_members,
                                       .n_members = sizeof(fb_members) / sizeof(fb_members[0])};

// The `video` wrapper reads the same descriptor, so `machine.video.width` and
// `machine.video.framebuffer.width` both work -- a card's geometry is
// reachable at `slot[N].card.mode.width` and the built-in chips should not
// need a deeper path for the same fact.
static const class_desc_t display_video_class = {.name = "video",
                                                 .doc = "The built-in video output: geometry and framebuffer",
                                                 .members = fb_members,
                                                 .n_members = sizeof(fb_members) / sizeof(fb_members[0])};

struct object *display_attach_framebuffer(struct object *parent, display_fb_node_t *node) {
    if (!parent || !node)
        return NULL;
    return object_attach_new(parent, &display_fb_class, node, "framebuffer", "Framebuffer", 10);
}

// --- machine.video, for the soldered-down producers -------------------------

struct object *display_attach_video_node(display_fb_node_t *node, const char *label) {
    if (!node)
        return NULL;
    struct object *video = object_new(&display_video_class, node, "video");
    if (!video)
        return NULL;
    object_set_label(video, label ? label : "Video");
    object_set_order(video, OBJ_ORDER_VIDEO);
    object_attach_new(video, &display_fb_class, node, "framebuffer", "Framebuffer", 10);
    object_attach(machine_object(), video);
    return video;
}

void display_detach_video_node(struct object *video) {
    if (!video)
        return;
    // object_destroy, not object_delete: this node owns an attached `framebuffer` child, and
    // object_delete frees only the node it is given -- it would orphan the
    // child, one leaked object per machine.boot.  Caught by ASan on a
    // pm9500 boot, where Control attaches one of these.
    object_destroy(&video);
}

// === The display a machine shows =============================================

display_t *system_display_synced(void) {
    return system_display_synced_of(system_config());
}

display_t *system_display_synced_of(config_t *cfg) {
    display_t *d = system_display_of(cfg);
    display_sync_pixels(d);
    return d;
}

// The machine's built-in display: the first object with the role "display"
// whose class says how to reach its raster (display_role_ops_t) and that has
// one now.  NULL with none.
static display_t *builtin_display(void) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("display", n)) != NULL; n++) {
        const class_desc_t *cls = object_class(o);
        const display_role_ops_t *ops = cls ? cls->role_ops : NULL;
        display_t *d = ops && ops->display ? ops->display(object_data(o)) : NULL;
        if (d)
            return d;
    }
    return NULL;
}

// System-level display accessor: the display device the monitor is plugged
// into.  A card (or a built-in video that is a slot device -- the SE/30's,
// the IIci's RBV, the TNT's Control, Gossamer's Rage Pro) marked connected
// by the configuration wins; otherwise the machine's own built-in video, its
// display controller (the Plus's, the Lisa's, the DAFB, CIVIC, Ariel, the
// V8's, Platinum).  Returns NULL when no machine is booted or the booted
// machine has no screen (a IIcx with no card seated, or a configuration that
// plugs no monitor in).
display_t *system_display(void) {
    return system_display_of(system_config());
}

// The last boot's note on an emptied seat (system_display_note)
static char s_display_note[192];

void system_set_display_note(const char *note) {
    snprintf(s_display_note, sizeof s_display_note, "%s", note ? note : "");
}

const char *system_display_note(void) {
    return s_display_note;
}

display_t *system_display_of(config_t *cfg) {
    if (!cfg || !cfg->machine)
        return NULL;
    display_t *connected = card_slots_display(cfg);
    if (connected)
        return connected;
    return builtin_display();
}

// ============================================================================
// Framebuffer images: checksums, PNG save and compare
// ============================================================================
//
// Pixel-format support: 1/2/4/8 bpp indexed (through the display's CLUT),
// 16-bit 555/565 and 32-bit XRGB; any other format is a hard error.

// Calculate a simple checksum of the framebuffer for fast screen comparison.
// v1 hashes every byte of `bits`; CLUT inclusion (so palette-only changes
// hash differently) lands with the indexed/direct format expansion.
uint32_t framebuffer_checksum(const display_t *d) {
    if (!d || !d->bits)
        return 0;
    const size_t fb_bytes = (size_t)d->stride * d->height;
    uint32_t checksum = 0;
    for (size_t i = 0; i < fb_bytes; i++) {
        checksum = checksum * 31 + d->bits[i];
    }
    return checksum;
}

// Calculate checksum for a region of the framebuffer (top, left, bottom, right)
// Region is specified in pixels.

uint32_t framebuffer_region_checksum(const display_t *d, int top, int left, int bottom, int right) {
    if (!d || !d->bits)
        return 0;
    // Colour displays: hash the bytes backing each row's span.  Before this,
    // every format except 1 bpp returned 0 — silently, so a caller comparing
    // two regions on an 8 bpp machine compared 0 with 0 and could never see
    // a difference.  That is how av-speech-recognition.spec.ts came to
    // "prove" a Finder window had not opened when it had never been able to
    // tell.  1 bpp keeps its exact bit-packing walk below so existing
    // baselines are unchanged.
    if (d->format != PIXEL_1BPP_MSB) {
        // display.h owns bits-per-pixel.  This was a third
        // copy of that switch, with a 0 return meaning "not a format I can
        // walk"; display_bpp answers for every format in the enum and faults
        // on anything else, so the sentinel had nothing left to signal.
        unsigned bpp = display_bpp(d->format);
        // Byte span of the row segment, rounded outwards for sub-byte
        // formats (a partial byte still changes when the region does).
        size_t first = ((size_t)left * bpp) / 8;
        size_t last = (((size_t)right * bpp) + 7) / 8; // exclusive
        uint32_t checksum = 0;
        for (int y = top; y < bottom; y++) {
            const uint8_t *row = d->bits + (size_t)y * d->stride;
            for (size_t i = first; i < last; i++)
                checksum = checksum * 31 + row[i];
        }
        return checksum;
    }
    const uint8_t *fb = d->bits;
    const uint32_t stride = d->stride;
    uint32_t checksum = 0;

    // Process each row in the region.  The byte accumulator must reset at
    // each row boundary (independent of `left % 8`), so we initialise it
    // here rather than relying on byte_bit==7 inside the loop — that path
    // fires only when `left` is byte-aligned and would leak bits across
    // rows otherwise.
    for (int y = top; y < bottom; y++) {
        uint8_t accum_byte = 0;
        // Process each pixel in the row, packing into bytes
        for (int x = left; x < right; x++) {
            int byte_idx = y * (int)stride + (x / 8);
            int bit_idx = 7 - (x % 8); // MSB first
            int bit = (fb[byte_idx] >> bit_idx) & 1;

            int rel_x = x - left;
            int byte_bit = 7 - (rel_x % 8);
            if (byte_bit == 7)
                accum_byte = 0; // Start new byte
            if (bit)
                accum_byte |= (1 << byte_bit);
            if (byte_bit == 0 || x == right - 1) {
                checksum = checksum * 31 + accum_byte;
                accum_byte = 0;
            }
        }
    }
    return checksum;
}

// Convert one row of a live framebuffer to packed RGBA (no PNG filter
// byte).  Pulled out of save_framebuffer_as_png so screen.match can
// compare any pixel format against an RGBA reference PNG without
// going through a temp PNG round-trip.
//
// `out_rgba` must point to at least `width * 4` bytes.
static void framebuffer_row_to_rgba(const display_t *d, int y, uint8_t *out_rgba) {
    // The conversion itself is display.h's (display_row_to_rgba): it was
    // written twice in this file, byte for byte, and the PNG writer below is
    // the other copy.
    display_row_to_rgba(d, (uint32_t)y, out_rgba);
}

// Whether display d can be converted to RGBA by framebuffer_row_to_rgba:
// it has a framebuffer, a pixel format the converter knows and, when
// indexed, a CLUT.  Prints why not (`verb` names the PNG operation, "match"
// or "save") and returns a negative errno; 0 when it can.
static int framebuffer_check_exportable(const display_t *d, const char *verb) {
    if (!d || !d->bits) {
        out_printf("Error: No active display.\n");
        return -EINVAL;
    }
    switch (d->format) {
    case PIXEL_1BPP_MSB:
    case PIXEL_2BPP_MSB:
    case PIXEL_4BPP_MSB:
    case PIXEL_8BPP:
    case PIXEL_16BPP_555:
    case PIXEL_16BPP_565:
    case PIXEL_32BPP_XRGB:
        break;
    default:
        out_printf("Error: PNG %s: unsupported pixel format %d.\n", verb, (int)d->format);
        return -ENOTSUP;
    }
    if ((d->format == PIXEL_2BPP_MSB || d->format == PIXEL_4BPP_MSB || d->format == PIXEL_8BPP) &&
        (!d->clut || d->clut_len == 0)) {
        out_printf("Error: PNG %s: indexed format with no CLUT.\n", verb);
        return -EINVAL;
    }
    return 0;
}

// Largest PNG file display_png_load reads (a reference screenshot is a few
// MB at most)
#define PNG_FILE_MAX (64u << 20)

int display_png_load(const char *filename, int expected_width, int expected_height, uint8_t *out_rgba) {
    uint8_t *file_data = NULL;
    size_t file_size = 0;
    int rc = read_file(filename, PNG_FILE_MAX, &file_data, &file_size);
    if (rc != 0) {
        out_printf("Error: Cannot read '%s': %s.\n", filename, strerror(-rc));
        return -EINVAL;
    }
    // The codec decodes; this checks the result fits the screen
    uint32_t width = 0, height = 0;
    uint8_t *rgba = NULL;
    rc = codec_png_decode_rgba(file_data, file_size, &width, &height, &rgba);
    free(file_data);
    if (rc < 0) {
        out_printf("Error: Cannot decode PNG '%s': %s.\n", filename, codec_strerror(rc));
        return -EINVAL;
    }
    if ((int)width != expected_width || (int)height != expected_height) {
        free(rgba);
        out_printf("Error: PNG dimensions %ux%u don't match screen %dx%d.\n", width, height, expected_width,
                   expected_height);
        return -EINVAL;
    }
    memcpy(out_rgba, rgba, (size_t)width * height * 4);
    free(rgba);
    return 0;
}

// The last reference PNG decoded for a screen compare, kept so a polling
// screen.matches does not re-read and re-inflate the file on every call.
// Keyed by path, size, modification time and the screen's geometry; a
// re-saved file (match_or_save) changes its time or size and is re-read.
static struct {
    char *path;
    off_t size;
    time_t mtime;
    int width, height;
    uint8_t *rgba;
} s_png_cache;

// display_png_load through s_png_cache
static int load_png_cached(const char *filename, int width, int height, uint8_t *out_rgba) {
    struct stat st;
    size_t bytes = (size_t)width * (size_t)height * 4;
    bool have_stat = stat(filename, &st) == 0;
    if (have_stat && s_png_cache.rgba && s_png_cache.width == width && s_png_cache.height == height &&
        s_png_cache.size == st.st_size && s_png_cache.mtime == st.st_mtime && strcmp(s_png_cache.path, filename) == 0) {
        memcpy(out_rgba, s_png_cache.rgba, bytes);
        return 0;
    }
    int rc = display_png_load(filename, width, height, out_rgba);
    if (rc < 0 || !have_stat)
        return rc;
    // Remember this one (best effort: a failed allocation just skips caching)
    uint8_t *copy = malloc(bytes);
    char *path = strdup(filename);
    if (!copy || !path) {
        free(copy);
        free(path);
        return rc;
    }
    memcpy(copy, out_rgba, bytes);
    free(s_png_cache.rgba);
    free(s_png_cache.path);
    s_png_cache.rgba = copy;
    s_png_cache.path = path;
    s_png_cache.size = st.st_size;
    s_png_cache.mtime = st.st_mtime;
    s_png_cache.width = width;
    s_png_cache.height = height;
    return rc;
}

// Compare current framebuffer with a reference PNG file.
// Returns 0 if match, 1 if mismatch, a negative errno on error.
//
// Compares in RGBA space (8 bits per channel, 4 bytes per pixel) so
// every pixel format save_framebuffer_as_png supports — 1/2/4/8 bpp
// indexed, 16-bit 5-5-5, and 32-bit XRGB — also matches.  Indexed
// formats need the live CLUT to be populated; if the framebuffer is
// indexed and the CLUT is empty (e.g. screenshot before the OS has
// uploaded a palette) the live conversion will see clut_len == 0 and
// the colour bytes will be zero, which won't match a real reference
// — that's intentional, the test should screenshot post-CLUT-load.
//
// `exclude_rects` points to `n_rects` consecutive {top, left, bottom,
// right} quads (half-open).  Those pixels are zeroed in BOTH the live and
// reference buffers before the compare, so any phase-dependent content
// there is ignored.  Callers must validate the bounds; out-of-range values
// are clamped defensively here.
//
// More than one region because a single frame can carry more than one
// phase-dependent field, and a bounding box over both would blank whatever
// sits between them.  The About This Macintosh rows are the case that
// forced it: the menu-bar clock in the top right AND the Finder's "Largest
// Unused Block" figure lower down, with "Total Memory" -- an assertion the
// row exists to make -- sitting between the two.
int match_framebuffer_with_png(const display_t *d, const char *filename, const int *exclude_rects, int n_rects) {
    if (framebuffer_check_exportable(d, "match") < 0)
        return -EINVAL;

    const size_t rgba_bytes = (size_t)d->width * (size_t)d->height * 4;
    uint8_t *fb_rgba = malloc(rgba_bytes);
    uint8_t *ref_rgba = malloc(rgba_bytes);
    if (!fb_rgba || !ref_rgba) {
        free(fb_rgba);
        free(ref_rgba);
        out_printf("Error: Out of memory.\n");
        return -EINVAL;
    }
    for (uint32_t y = 0; y < d->height; y++)
        framebuffer_row_to_rgba(d, (int)y, fb_rgba + (size_t)y * d->width * 4);
    if (load_png_cached(filename, (int)d->width, (int)d->height, ref_rgba) < 0) {
        free(fb_rgba);
        free(ref_rgba);
        return -EINVAL;
    }
    // Mask the excluded region (if any) in both buffers so phase-dependent
    // pixels there don't affect the compare.  Clamp to the framebuffer.
    for (int r = 0; exclude_rects && r < n_rects; r++) {
        const int *q = exclude_rects + r * 4;
        int top = q[0], left = q[1], bottom = q[2], right = q[3];
        if (top < 0)
            top = 0;
        if (left < 0)
            left = 0;
        if (bottom > (int)d->height)
            bottom = (int)d->height;
        if (right > (int)d->width)
            right = (int)d->width;
        // A rect wholly off-screen or inverted after clamping masks nothing
        if (right <= left || bottom <= top)
            continue;
        for (int y = top; y < bottom; y++) {
            size_t off = ((size_t)y * d->width + left) * 4;
            size_t span = (size_t)(right - left) * 4;
            memset(fb_rgba + off, 0, span);
            memset(ref_rgba + off, 0, span);
        }
    }
    int match = (memcmp(fb_rgba, ref_rgba, rgba_bytes) == 0);
    free(fb_rgba);
    free(ref_rgba);
    return match ? 0 : 1;
}

// Save framebuffer as PNG to the given file path.
// Emits an 8-bit RGBA truecolour PNG whatever the display's pixel format;
// indexed formats are decoded through the display's CLUT.
int save_framebuffer_as_png(const display_t *d, const char *filename) {
    if (framebuffer_check_exportable(d, "save") < 0)
        return -EINVAL;
    const int width = (int)d->width;
    const int height = (int)d->height;

    // Convert framebuffer to 8-bit RGBA, one row at a time (display.h's
    // per-pixel decode, shared with framebuffer_row_to_rgba)
    uint8_t *rgba = malloc((size_t)width * (size_t)height * 4);
    if (!rgba) {
        out_printf("Error: Out of memory.\n");
        return -ENOMEM;
    }
    for (int y = 0; y < height; y++)
        framebuffer_row_to_rgba(d, y, rgba + (size_t)y * (size_t)width * 4);

    // Encode (codec_png.h).  A 640x480 screen is 1.2 MB raw and about 12 KB
    // compressed, which is what makes committing a reference image per test
    // milestone reasonable.
    uint8_t *file = NULL;
    size_t file_len = 0;
    int rc = codec_png_encode_rgba(rgba, (uint32_t)width, (uint32_t)height, &file, &file_len);
    free(rgba);
    if (rc < 0) {
        out_printf("Error: Cannot encode PNG: %s.\n", codec_strerror(rc));
        return -EINVAL;
    }

    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        free(file);
        out_printf("Error: Cannot open file '%s' for writing.\n", filename);
        return -EIO;
    }
    bool ok = fwrite(file, 1, file_len, fp) == file_len;
    free(file);
    // A failed close loses buffered bytes as surely as a failed write
    if (fclose(fp) != 0)
        ok = false;
    if (!ok) {
        out_printf("Error: Failed to write to file '%s'.\n", filename);
        return -EIO;
    }
    out_printf("Screenshot saved to '%s' (%dx%d).\n", filename, width, height);
    return 0;
}

// ============================================================================
// machine.screen
// ============================================================================
//
// The display the user sees, one per machine, with the machine as its data
// and no saved state.  Each method reads the display the machine's monitor
// is on (system_display_of) and delegates to the framebuffer image helpers
// above; the geometry is the display's own, read through `source`.

// The screen's records (frames) come from machine.screen
LOG_GATE(screen);

struct screen {
    struct config *cfg; // the machine whose display this is
    struct object *node; // machine.screen
    uint64_t frames; // frame-units completed since the machine was built
    // The dirty audit (screen.dirty_audit): each frame, the rows of the
    // display that changed since the last frame must lie in the rows its
    // dirty flags name; a row that changed outside them is a miss.
    bool audit;
    uint64_t misses;
    uint8_t *prev; // the last frame taken
    size_t prev_cap;
    const display_t *prev_d;
    uint32_t prev_stride, prev_height;
};

// The renderer's view of one frame, kept in a headless run: compare the
// display with the frame taken last time, count the rows that changed
// without a dirty flag covering them, then take the frame (which re-arms the
// display's write tracking exactly as the renderer does).
static void screen_audit(screen_t *sc) {
    display_t *d = system_display_of(sc->cfg);
    if (!d || !d->bits || !d->stride || !d->height || d->presented_externally)
        return;
    display_sync_pixels(d);
    size_t len = (size_t)d->stride * d->height;
    if (sc->prev && sc->prev_d == d && sc->prev_stride == d->stride && sc->prev_height == d->height &&
        !d->shape_dirty) {
        uint32_t y0 = d->fb_dirty ? d->dirty_y0 : 0, y1 = d->fb_dirty ? d->dirty_y1 : 0;
        for (uint32_t y = 0; y < d->height; y++) {
            if (y >= y0 && y < y1)
                continue;
            if (memcmp(sc->prev + (size_t)y * d->stride, d->bits + (size_t)y * d->stride, d->stride) != 0) {
                sc->misses++;
                LOG_ALERT("screen.dirty_audit: frame %llu row %u changed outside the dirty rows [%u, %u)",
                          (unsigned long long)sc->frames, y, y0, y1);
                break;
            }
        }
    }
    if (len > sc->prev_cap) {
        uint8_t *p = realloc(sc->prev, len);
        if (!p)
            return;
        sc->prev = p;
        sc->prev_cap = len;
    }
    memcpy(sc->prev, d->bits, len);
    sc->prev_d = d;
    sc->prev_stride = d->stride;
    sc->prev_height = d->height;
    display_frame_shown(d);
}

// A frame-unit completed: the screen is the one just before the next retrace
LOG_EVENT_EX(frame_ev, screen, 3, "frame", LOG_INSTANT, (.doc = "A frame-unit ran to completion"), "frame {n}",
             F_U64(n))

void screen_frame_done(void) {
    config_t *cfg = system_running();
    screen_t *sc = cfg ? cfg->screen : NULL;
    if (!sc)
        return;
    sc->frames++;
    log_event(&frame_ev, sc->node, (unsigned long long)sc->frames);
    if (sc->audit)
        screen_audit(sc);
}

// The display the machine's screen shows, its pixels made current; NULL
// when the monitor is on no display.
static const display_t *screen_display(struct object *self) {
    const screen_t *sc = object_data(self);
    return sc ? system_display_synced_of(sc->cfg) : NULL;
}

static DEF_METHOD(screen_method_save) {
    const char *path = argv[0].s;
    if (!*path)
        return val_err("screen.save: empty path");
    if (!path_has_ext(path, ".png"))
        return val_err("screen.save: path must end in .png (got '%s')", path);
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.save: framebuffer not available");
    if (save_framebuffer_as_png(d, path) < 0)
        return val_err("screen.save: failed to save '%s'", path);
    return val_none();
}

// `screen.match(reference)` — bitwise compare the framebuffer against
// a reference PNG.  A mismatch is a HARD failure: returns val_err so
// the path-form dispatcher (and hence the headless script runner)
// propagates non-zero out, failing the integration test.  Use
// `screen.match_or_save` for the non-fatal diagnostic flow.
// Parse the optional exclude rectangles shared by `screen.match` and
// `screen.matches`: the reference alone (whole-screen compare) or the
// reference plus up to SCREEN_MAX_EXCLUDE_RECTS complete (top, left, bottom,
// right) quads — reject anything in between.  Writes them into `rect`
// (4 ints each); returns the count, or -1 with *err_out set.
#define SCREEN_MAX_EXCLUDE_RECTS 3
static int screen_parse_exclude_rects(const char *who, const display_t *d, int argc, const value_t *argv,
                                      int rect[SCREEN_MAX_EXCLUDE_RECTS * 4], value_t *err_out) {
    if ((argc - 1) % 4 != 0 || (argc - 1) / 4 > SCREEN_MAX_EXCLUDE_RECTS) {
        *err_out = val_err("%s: expected (reference) or (reference, top, left, bottom, right) with up to %d "
                           "rectangles",
                           who, SCREEN_MAX_EXCLUDE_RECTS);
        return -EINVAL;
    }
    int n = (argc - 1) / 4;
    for (int r = 0; r < n; r++) {
        int base = 1 + r * 4;
        int top = (int)argv[base].i, left = (int)argv[base + 1].i;
        int bottom = (int)argv[base + 2].i, right = (int)argv[base + 3].i;
        if (top < 0 || left < 0 || bottom <= top || right <= left || bottom > (int)d->height || right > (int)d->width) {
            *err_out = val_err("%s: invalid exclude region %d for (0,0)-(%u,%u)", who, r + 1, d->width, d->height);
            return -EINVAL;
        }
        rect[r * 4] = top;
        rect[r * 4 + 1] = left;
        rect[r * 4 + 2] = bottom;
        rect[r * 4 + 3] = right;
    }
    return n;
}

static DEF_METHOD(screen_method_match) {
    const char *ref = argv[0].s;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.match: framebuffer not available");
    int rect[SCREEN_MAX_EXCLUDE_RECTS * 4];
    value_t err = val_none();
    int n_rects = screen_parse_exclude_rects("screen.match", d, argc, argv, rect, &err);
    if (n_rects < 0)
        return err;
    int result = match_framebuffer_with_png(d, ref, n_rects ? rect : NULL, n_rects);
    if (result < 0) {
        out_printf("MATCH FAILED: Error loading reference image '%s'.\n", ref);
        return val_err("screen.match: cannot load reference '%s'", ref);
    }
    if (result == 0) {
        out_printf("MATCH OK: Screen matches '%s'.\n", ref);
        return val_bool(true);
    }
    out_printf("MATCH FAILED: Screen does not match '%s'.\n", ref);
    return val_err("screen.match: screen does not match '%s'", ref);
}

// `screen.matches(reference[, top, left, bottom, right])` — the non-fatal
// twin of `screen.match`: same comparison (including the optional exclude
// rectangle), VK_BOOL result, no abort, no diff artifacts, and no per-call
// output (it is a polling primitive — wait_match() in the integration
// library calls it every few million cycles).  An unreadable reference is
// still a hard error: polling against a missing golden would spin to the
// ceiling and report a timeout instead of the actual mistake.
static DEF_METHOD(screen_method_matches) {
    const char *ref = argv[0].s;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.matches: framebuffer not available");
    int rect[SCREEN_MAX_EXCLUDE_RECTS * 4];
    value_t err = val_none();
    int n_rects = screen_parse_exclude_rects("screen.matches", d, argc, argv, rect, &err);
    if (n_rects < 0)
        return err;
    int result = match_framebuffer_with_png(d, ref, n_rects ? rect : NULL, n_rects);
    if (result < 0)
        return val_err("screen.matches: cannot load reference '%s'", ref);
    return val_bool(result == 0);
}

static DEF_METHOD(screen_method_match_or_save) {
    const char *ref = argv[0].s;
    const char *actual = (argc >= 2 && argv[1].s && *argv[1].s) ? argv[1].s : NULL;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.match_or_save: framebuffer not available");
    int result = match_framebuffer_with_png(d, ref, NULL, 0);
    if (result < 0) {
        out_printf("MATCH FAILED: Error loading reference image.\n");
        if (actual)
            save_framebuffer_as_png(d, actual);
        return val_bool(false);
    }
    if (result == 0) {
        out_printf("MATCH OK: Screen matches '%s'.\n", ref);
        return val_bool(true);
    }
    if (actual) {
        save_framebuffer_as_png(d, actual);
        out_printf("MATCH FAILED: Screen does not match '%s'. Saved actual to '%s'.\n", ref, actual);
    } else {
        out_printf("MATCH FAILED: Screen does not match '%s'.\n", ref);
    }
    return val_bool(false);
}

static DEF_METHOD(screen_method_checksum) {
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.checksum: framebuffer not available");
    if (argc == 0)
        return val_uint(4, framebuffer_checksum(d)); // unsigned: no sign-extension of bit 31
    if (argc < 4)
        return val_err("screen.checksum: expected (top, left, bottom, right) or no args");
    int64_t t = argv[0].i, l = argv[1].i, b = argv[2].i, r = argv[3].i;
    if (t < 0 || l < 0 || b <= t || r <= l || b > (int64_t)d->height || r > (int64_t)d->width)
        return val_err("screen.checksum: invalid region bounds (0,0)-(%u,%u)", d->width, d->height);
    return val_uint(4, framebuffer_region_checksum(d, (int)t, (int)l, (int)b, (int)r));
}

// `machine.screen.source` — an attribute whose value is a reference to the
// `framebuffer` view of the selected display (the one system_display
// returns: a connected card, else the built-in video), which prints as its
// canonical path.  The geometry is that object's (`source.width`,
// `.height`, `.depth`, `.stride`, `.format`, `.par_w`, `.par_h`): the
// screen has no second name for it.  Re-resolved on each read, so a card
// swap or a machine teardown can never leave it dangling.  None when no
// display has the monitor.
typedef struct {
    const display_t *want;
    struct object *found;
} screen_source_find_t;

static bool screen_source_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first,
                                void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    screen_source_find_t *f = ud;
    if (f->found)
        return false;
    if (object_class(o) == &display_fb_class && display_fb_object_display(o) == f->want) {
        f->found = o;
        return false;
    }
    return true;
}

static DEF_GETTER(screen_attr_source) {
    const screen_t *sc = object_data(self);
    screen_source_find_t f = {.want = sc ? system_display_of(sc->cfg) : NULL, .found = NULL};
    if (!f.want)
        return val_none();
    const object_visitor_t v = {.object = screen_source_visit};
    object_walk(machine_object(), &v, &f);
    return f.found ? val_obj(f.found) : val_none();
}

static DEF_GETTER(screen_attr_dirty_audit_get) {
    const screen_t *sc = object_data(self);
    return val_bool(sc && sc->audit);
}

static DEF_SETTER(screen_attr_dirty_audit_set) {
    screen_t *sc = object_data(self);
    if (!sc)
        return val_err("screen not available");
    sc->audit = in.b;
    sc->prev_d = NULL; // the next frame starts the compare afresh
    return val_none();
}

static DEF_GETTER(screen_attr_dirty_misses) {
    const screen_t *sc = object_data(self);
    return val_uint(8, sc ? sc->misses : 0);
}

static const arg_decl_t screen_save_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Output PNG path (must end in .png)"},
};
// The four grouped, optional edges of one exclude region: `sfx` suffixes the
// names ("", "2", "3"), `lead` starts the docs ("Exclude", "Second exclude")
#define EXCLUDE_RECT_ARGS(sfx, lead)                                                                                   \
    {.name = "top" sfx,                                                                                                \
     .kind = VK_INT,                                                                                                   \
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                           \
     .doc = lead "-region top edge"},                                                                                  \
        {.name = "left" sfx,                                                                                           \
         .kind = VK_INT,                                                                                               \
         .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                       \
         .doc = lead "-region left edge"},                                                                             \
        {.name = "bottom" sfx,                                                                                         \
         .kind = VK_INT,                                                                                               \
         .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                       \
         .doc = lead "-region bottom edge"},                                                                           \
    {                                                                                                                  \
        .name = "right" sfx, .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                   \
        .doc = lead "-region right edge"                                                                               \
    }

// screen.match and screen.matches: a reference PNG and up to three exclude
// regions (one table: the two methods take the same arguments)
static const arg_decl_t screen_match_args[] = {
    {.name = "reference", .kind = VK_STRING, .doc = "Reference PNG path"},
    EXCLUDE_RECT_ARGS("", "Exclude"),
    EXCLUDE_RECT_ARGS("2", "Second exclude"),
    EXCLUDE_RECT_ARGS("3", "Third exclude"),
};
static const arg_decl_t screen_match_or_save_args[] = {
    {.name = "reference", .kind = VK_STRING, .doc = "Reference PNG path"},
    {.name = "actual",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Path to write current screen on miss"},
};
static const arg_decl_t screen_checksum_args[] = {
    {.name = "top",    .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED, .doc = "Region top edge" },
    {.name = "left",   .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED, .doc = "Region left edge"},
    {.name = "bottom",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,
     .doc = "Region bottom edge"                                                                                        },
    {.name = "right",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,
     .doc = "Region right edge"                                                                                         },
};
static const member_t screen_members[] = {
    {.kind = MK_ATTR,
     .name = "source",
     .doc = "The selected display's framebuffer (an object reference): its width, height, depth, stride, format, "
            "par_w and par_h", .attr = {.type = VK_OBJECT, .validation_flags = OBJ_ARG_NONE_OK, .get = screen_attr_source, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "dirty_audit",
     .flags = M_CAT_ADVANCED,
     .doc = "Check the display's dirty flags every frame, as the renderer trusts them: a row that changed outside the "
            "rows the flags name counts in dirty_misses (headless; the environment variable GS_DISPLAY_AUDIT=1 sets it "
            "at build)", .attr = {.type = VK_BOOL, .get = screen_attr_dirty_audit_get, .set = screen_attr_dirty_audit_set}},
    {.kind = MK_ATTR,
     .name = "dirty_misses",
     .flags = M_CAT_ADVANCED,
     .doc = "Frames in which the dirty audit found a changed row its dirty flags did not name",
     .attr = {.type = VK_UINT, .get = screen_attr_dirty_misses, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "save",
     .doc = "Save the current framebuffer to a PNG file",
     .method = {METHOD_ARGS(screen_save_args), .result = VK_NONE, .fn = screen_method_save}},
    {.kind = MK_METHOD,
     .name = "match",
     .flags = M_CAT_ADVANCED,
     .doc = "Compare the framebuffer against a reference PNG (true if identical); optional "
            "(top, left, bottom, right) excludes a region from the compare", .method = {METHOD_ARGS(screen_match_args), .result = VK_BOOL, .fn = screen_method_match}},
    {.kind = MK_METHOD,
     .name = "matches",
     .flags = M_CAT_ADVANCED,
     .doc = "Non-fatal `match`: true/false without aborting, artifacts, or output (polling primitive); optional "
            "(top, left, bottom, right) excludes a region from the compare", .method = {METHOD_ARGS(screen_match_args), .result = VK_BOOL, .fn = screen_method_matches}},
    {.kind = MK_METHOD,
     .name = "match_or_save",
     .flags = M_CAT_ADVANCED,
     .doc = "Like `match`, but also write the current screen to `actual` on mismatch",
     .method = {METHOD_ARGS(screen_match_or_save_args), .result = VK_BOOL, .fn = screen_method_match_or_save}},
    {.kind = MK_METHOD,
     .name = "checksum",
     .flags = M_CAT_ADVANCED,
     .doc = "Polynomial hash of the framebuffer (full screen or top/left/bottom/right region)",
     .method = {METHOD_ARGS(screen_checksum_args), .result = VK_UINT, .fn = screen_method_checksum}},
};

static const class_desc_t screen_class = {
    .name = "screen",
    .members = screen_members,
    .n_members = sizeof(screen_members) / sizeof(screen_members[0]),
    .doc = "The machine's display",
};

// === machine.screen life cycle =============================================

screen_t *screen_init(struct config *cfg) {
    screen_t *sc = calloc(1, sizeof *sc);
    if (!sc)
        return NULL;
    sc->cfg = cfg;
    const char *audit = getenv("GS_DISPLAY_AUDIT");
    sc->audit = audit && *audit && *audit != '0';
    sc->node = object_attach_new(machine_object(), &screen_class, sc, "screen", "Screen", OBJ_ORDER_SCREEN);
    return sc;
}

void screen_delete(screen_t *sc) {
    if (!sc)
        return;
    if (sc->misses)
        fprintf(stderr, "screen.dirty_audit: %llu frame(s) with a change the dirty flags missed\n",
                (unsigned long long)sc->misses);
    object_destroy(&sc->node);
    free(sc->prev);
    free(sc);
}
