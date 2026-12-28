// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// display_class.h
// The one `framebuffer` object node every display source exposes.
//
// `machine.screen.source` is a reference edge precisely so a script can read
// the active framebuffer without knowing which bus it is on.  That only works
// if the node on the far end is the SAME node.  It was not: the NuBus node
// called its byte count `raw_size` and the PCI one called it `size`, NuBus
// typed width/height/depth as VK_INT and PCI as VK_UINT, and only NuBus had
// `format` -- so a script reading `.raw_size` worked on a IIcx and errored on
// a pm9500, and one reading `.format` worked on NuBus only.
// The built-in video chips had no framebuffer node at all, which is why the
// headless-debug workflow on a Quadra or an 8100 was strictly poorer than on
// a card-based machine.
//
// A source attaches this class with a display_fb_node_t describing how to
// reach its live display_t.  Nothing is copied: every read goes to the
// producer's descriptor at the moment of the read.

#ifndef DISPLAY_CLASS_H
#define DISPLAY_CLASS_H

#include "display.h"
#include "object.h"

#include <stdint.h>

// A display controller's operations (class_desc_t.role_ops of a class with
// role "display" that is built-in video, no slot's card): its raster, NULL
// while it has none.  system_display shows the first built-in display that
// has a raster when no card has the monitor.
typedef struct display_role_ops {
    display_t *(*display)(void *self);
} display_role_ops_t;

// How one source's framebuffer node reaches its state.  The struct must
// outlive the node; sources keep it beside the rest of their node storage.
typedef struct display_fb_node {
    void *owner; // producer-defined (the card, the chip state, ...)
    // The live descriptor, or NULL when the source currently has none (a
    // refused scanout, an empty socket).  Every attribute reads 0 / "" then.
    display_t *(*resolve)(void *owner);
    // The guest PHYSICAL address of the first displayed byte -- the same
    // meaning on every source (a NuBus card's slot or super-slot space, a PCI
    // card's aperture, a built-in chip's VRAM window, main RAM), so a script
    // can peek `base` on any machine and read the top-left pixel.  0 when the
    // displayed frame is not in guest-addressable memory (the blank a
    // refused or blanked scanout shows, a composed overlay frame).  Optional:
    // without it `base` reads 0.
    uint64_t (*base)(void *owner);
} display_fb_node_t;

// The shared class.  instance_data must be a display_fb_node_t *.
extern const class_desc_t display_fb_class;

// The live descriptor behind a `framebuffer` node (NULL when it has none
// now, or `fb` is not one): what machine.screen.source matches against the
// selected display.
display_t *display_fb_object_display(struct object *fb);

// Attach a `framebuffer` view under `parent` (a built-in display object),
// reading `node` (which must outlive it).  Returns the node, or NULL; it goes
// with `parent`.
struct object *display_attach_framebuffer(struct object *parent, display_fb_node_t *node);

// Attach `machine.video` with a `framebuffer` child, for a machine whose
// display comes from a soldered-down chip rather than from a card -- DAFB,
// Civic, Ariel, Control, RBV, the SE/30's built-in video.  Those machines had
// no framebuffer node at all, so on a Quadra or an 8100 there was no way to
// read the stride, the pixel format or the scan base from the shell, and the
// headless-debug workflow was strictly poorer than on a card-based machine.
//
// `node` must outlive the machine (the chip's own state is the natural home).
// Returns the `video` node, or NULL; the caller owns detaching it at teardown.
struct object *display_attach_video_node(display_fb_node_t *node, const char *label);

// Tear down what display_attach_video_node built.
void display_detach_video_node(struct object *video);

// === machine.screen ===

// machine.screen, the display the user sees: per machine, made by
// system_create once the machine is built and deleted with it.  Its methods
// read the machine's selected display; its `source` names it.
struct config;
typedef struct screen screen_t;
screen_t *screen_init(struct config *cfg);
void screen_delete(screen_t *sc);

// Counts a completed frame-unit and emits the screen's `frame` event
// (scheduler_run_frame calls it, beside its frame hook)
void screen_frame_done(void);

// === Framebuffer images ===

// Each takes a const display_t * so the helper can read `bits`, `width`,
// `height`, `stride`, `format`, and, for the indexed formats, `clut`.
uint32_t framebuffer_checksum(const display_t *d);
uint32_t framebuffer_region_checksum(const display_t *d, int top, int left, int bottom, int right);

// Compare the framebuffer against a reference PNG: 0 on a match, 1 on a
// mismatch, a negative errno on an error (printed).  `exclude_rects` points to `n_rects`
// {top, left, bottom, right} quads (half-open) whose pixels are masked out
// of the comparison in both images (blinking carets and other incidental,
// phase-dependent pixels); NULL compares the whole screen.
int match_framebuffer_with_png(const display_t *d, const char *filename, const int *exclude_rects, int n_rects);

// Save the framebuffer as an 8-bit RGBA PNG.  Returns 0 / a negative errno (printed).
int save_framebuffer_as_png(const display_t *d, const char *filename);

// Decode the PNG file `filename`, which must be width x height, into a
// caller-owned RGBA8888 buffer (width*height*4 bytes).  Returns 0 / a negative errno, the
// reason printed (machine.videoin.load's path, and the screen compares').
int display_png_load(const char *filename, int width, int height, uint8_t *out_rgba);

#endif // DISPLAY_CLASS_H
