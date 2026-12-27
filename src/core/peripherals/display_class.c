// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// display_class.c
// See display_class.h.  One framebuffer node, shared by every display source.

#include "display_class.h"

#include "card_slots.h"
#include "display.h"
#include "machine_profile.h"
#include "object_order.h"
#include "system.h"
#include "system_internal.h"

#include <stdio.h>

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
