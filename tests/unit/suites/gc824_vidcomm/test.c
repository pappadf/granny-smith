// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The 8*24 GC's two ways to a depth: the VidComm record and the RAMDAC's PCBR0.
// The VidComm mode change goes through display_set_scanout.  The
// request is guest-written geometry in the card's DRAM, so a raster that
// decodes but does not fit the 2 MB DRAM must not reach the renderer (or the
// card's own drawing engine).  The handler is static: the card source is
// included here to reach it.

#include "display_card_824gc_qd.h"
#include "../../../../src/core/peripherals/nubus/cards/display_card_824gc.c"

#include "test_assert.h"

// --- Stubs for the plumbing the card links against --------------------------

const uint8_t *declrom_builder_bytes(const declrom_builder_t *b, size_t *out_size) {
    (void)b;
    *out_size = 0;
    return NULL;
}
void declrom_builder_free(declrom_builder_t *b) {
    (void)b;
}
bool declrom_install_builtin(struct nubus_card *card, const char *card_id, const uint8_t *chip, size_t chip_size,
                             uint8_t *bus_buf, size_t bus_size) {
    (void)card, (void)card_id, (void)chip, (void)chip_size, (void)bus_buf, (void)bus_size;
    return false;
}
bool declrom_load_vrom_card(struct nubus_card *card, const char *card_id, const rom_image_t *restored, uint8_t *bus_buf,
                            size_t bus_size) {
    (void)card, (void)card_id, (void)restored, (void)bus_buf, (void)bus_size;
    return false;
}
struct declrom_builder *gsvrom_generate(gsvrom_personality_t p, const struct nubus_monitor *monitors) {
    (void)p, (void)monitors;
    return NULL;
}
void jmfb_apply_scanout(jmfb_regs_t *r, const jmfb_bind_t *b) {
    (void)r, (void)b;
}
uint32_t jmfb_bus_read(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, unsigned width, bool peek) {
    (void)r, (void)b, (void)rel, (void)width, (void)peek;
    return 0;
}
void jmfb_bus_write(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, uint32_t val, unsigned width) {
    (void)r, (void)b, (void)rel, (void)val, (void)width;
}
void nubus_assert_irq(nubus_card_t *card) {
    (void)card;
}
void nubus_deassert_irq(nubus_card_t *card) {
    (void)card;
}
// The card's frames and raster (nubus.c, card_registry.c): none in this rig.
bool nubus_card_beam(nubus_card_t *card, uint32_t vactive, uint32_t vtotal, uint32_t *line) {
    (void)card, (void)vactive, (void)vtotal, (void)line;
    return false;
}
uint64_t nubus_card_frame_ns(nubus_card_t *card) {
    (void)card;
    return 0;
}
uint64_t card_monitor_frame_ns(const card_monitor_t *row) {
    (void)row;
    return 0;
}
uint32_t card_monitor_vtotal(const card_monitor_t *row) {
    (void)row;
    return 0;
}
double scheduler_time_ns(struct scheduler *restrict s) {
    (void)s;
    return 0;
}
bool nubus_monitor_mode_lookup(const nubus_monitor_t *list, const char *id, const nubus_monitor_t **out_monitor,
                               int *out_depth_bpp) {
    (void)list, (void)id, (void)out_monitor, (void)out_depth_bpp;
    return false;
}
const nubus_monitor_t *nubus_kind_monitors(const nubus_card_kind_t *k, bool substitute) {
    (void)k, (void)substitute;
    return NULL;
}
const nubus_monitor_t *nubus_entry_monitor(const nubus_card_kind_t *k, const slot_opts_t *e) {
    (void)k, (void)e;
    return NULL;
}
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    (void)cls, (void)instance_data, (void)name;
    return NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent, (void)child;
}
void *object_data(struct object *o) {
    (void)o;
    return NULL;
}
void object_set_category(struct object *o, uint16_t category) {
    (void)o, (void)category;
}
void object_set_label(struct object *o, const char *label) {
    (void)o, (void)label;
}
void object_set_order(struct object *o, int order) {
    (void)o, (void)order;
}

uint8_t memory_debug_read_uint8(uint32_t addr) {
    (void)addr;
    return 0;
}
void memory_debug_read_block(uint32_t addr, uint8_t *dst, uint32_t len) {
    (void)addr;
    memset(dst, 0, len);
}
uint16_t memory_debug_read_uint16(uint32_t addr) {
    (void)addr;
    return 0;
}
uint32_t memory_debug_read_uint32(uint32_t addr) {
    (void)addr;
    return 0;
}
bool memory_debug_write_uint32(uint32_t addr, uint32_t value) {
    (void)addr, (void)value;
    return false;
}
void nubus_region_host(nubus_regions_t *rs, const char *name, uint8_t *host, uint32_t addr, uint32_t size,
                       bool writable) {
    (void)rs, (void)name, (void)host, (void)addr, (void)size, (void)writable;
}
void nubus_region_alias_sized(nubus_regions_t *rs, uint32_t addr, uint32_t original, uint32_t size) {
    (void)rs, (void)addr, (void)original, (void)size;
}
void nubus_region_alias(nubus_regions_t *rs, uint32_t addr, uint32_t original) {
    (void)rs, (void)addr, (void)original;
}
void nubus_region_device(nubus_regions_t *rs, uint32_t addr, uint32_t size, const char *name,
                         const struct memory_interface *iface, void *ctx) {
    (void)rs, (void)addr, (void)size, (void)name, (void)iface, (void)ctx;
}

// --- A card with just what gc_vidcomm reads: DRAM, the blank, the monitor ----

static display_card_824gc_priv_t *make_card(void) {
    display_card_824gc_priv_t *p = calloc(1, sizeof(*p));
    p->dram = calloc(1, GC824_DRAM_SIZE);
    p->blank = calloc(1, GC824_DRAM_SIZE);
    p->mon_w = 640;
    p->jmfb.raster_h = 480;
    p->display.width = 640;
    p->display.height = 480;
    p->display.stride = 1024;
    p->display.bits = p->dram + GC824_FB_OFFSET;
    p->display.format = PIXEL_1BPP_MSB;
    return p;
}

static void free_card(display_card_824gc_priv_t *p) {
    free(p->dram);
    free(p->blank);
    free(p);
}

// Publish a mode change the way the video driver does, and run it.
static void vidcomm(display_card_824gc_priv_t *p, uint32_t rowbytes, uint32_t bpp) {
    uint32_t vc = GC824_DRAM_VIDCOMM;
    dram_set_be32(p, vc + GC824_VC_FBBASE, 0x90000000u | (GC824_DRAM_OFFSET + GC824_FB_OFFSET));
    dram_set_be32(p, vc + GC824_VC_ROWBYTES, rowbytes);
    dram_set_be32(p, vc + GC824_VC_BPP, bpp);
    dram_set_be32(p, vc + GC824_VC_SCANLINES, 545);
    dram_set_be32(p, vc + GC824_VC_GO, 0x80000000u);
    gc_vidcomm(p, true);
}

// Whatever the request, the advertised raster lies inside the buffer behind it.
static void assert_backed(const display_card_824gc_priv_t *p) {
    const uint8_t *lo, *hi;
    if (p->display.bits >= p->dram && p->display.bits < p->dram + GC824_DRAM_SIZE) {
        lo = p->dram;
        hi = p->dram + GC824_DRAM_SIZE;
    } else {
        lo = p->blank;
        hi = p->blank + GC824_DRAM_SIZE;
    }
    ASSERT_TRUE(p->display.bits >= lo);
    ASSERT_TRUE(p->display.bits + (size_t)p->display.stride * p->display.height <= hi);
    // ...and the renderer's walk over it stays there too.
    volatile uint8_t sum = 0;
    for (size_t i = 0; i < (size_t)p->display.stride * p->display.height; i++)
        sum ^= p->display.bits[i];
    (void)sum;
}

TEST(a_legal_direct_mode_is_scanned_from_dram) {
    display_card_824gc_priv_t *p = make_card();
    vidcomm(p, 4096, 24); // 640x480 at 32 bpp with a 4096-byte row: fits
    ASSERT_TRUE(p->display.bits == p->dram + GC824_FB_OFFSET);
    ASSERT_EQ_INT((int)p->display.stride, 4096);
    ASSERT_EQ_INT((int)p->display.height, 480);
    ASSERT_EQ_INT((int)p->display.width, 640);
    ASSERT_TRUE(p->display.format == PIXEL_32BPP_XRGB);
    assert_backed(p);
    free_card(p);
}

TEST(a_raster_past_the_dram_is_refused) {
    display_card_824gc_priv_t *p = make_card();
    vidcomm(p, 8192, 24); // decodes (rowBytes <= 8192), but 8192 x 480 > 2 MB
    ASSERT_TRUE(p->display.bits == p->blank);
    assert_backed(p);
    // A later legal request is honoured again, at the monitor's full height.
    vidcomm(p, 1024, 8);
    ASSERT_TRUE(p->display.bits == p->dram + GC824_FB_OFFSET);
    ASSERT_EQ_INT((int)p->display.height, 480);
    free_card(p);
}

TEST(an_undecodable_depth_is_refused) {
    display_card_824gc_priv_t *p = make_card();
    vidcomm(p, 1024, 8);
    ASSERT_TRUE(p->display.format == PIXEL_8BPP);
    vidcomm(p, 1024, 12); // not a depth: used to be taken as 8 bpp
    ASSERT_TRUE(p->display.format == PIXEL_8BPP);
    ASSERT_EQ_INT((int)p->display.stride, 1024);
    vidcomm(p, 1024, 3);
    ASSERT_TRUE(p->display.format == PIXEL_8BPP);
    ASSERT_EQ_INT(dram_be32(p, GC824_DRAM_VIDCOMM + GC824_VC_ACK) >> 24, 0); // still acked
    assert_backed(p);
    free_card(p);
}

// The video driver's depth programming without the GC OS (loadCRTCandCLUT):
// select PCBR0 through the address port, then the depth word's high byte.
static void pcbr(display_card_824gc_priv_t *p, uint8_t reg, uint8_t v) {
    gc_write(p, GC824_REG_ACDC_ADDR, reg, 4);
    gc_write(p, GC824_REG_ACDC_PCBR, (uint32_t)v << 24, 4);
}

TEST(the_ramdac_depth_is_scanned) {
    display_card_824gc_priv_t *p = make_card();
    p->regs = calloc(GC824_REG_PAGES, sizeof *p->regs);
    gc_set_config(p, gc824_config(6)); // the 13" RGB
    // The first word of each depth's parameter block, and its row bytes
    static const struct {
        uint8_t pcbr0;
        pixel_format_t format;
        uint32_t stride;
    } modes[] = {
        {0x98, PIXEL_8BPP,       640 },
        {0x80, PIXEL_1BPP_MSB,   128 },
        {0x88, PIXEL_2BPP_MSB,   256 },
        {0x90, PIXEL_4BPP_MSB,   320 },
        {0x9E, PIXEL_16BPP_555,  1280},
        {0x9C, PIXEL_32BPP_XRGB, 2560},
        {0xC1, PIXEL_1BPP_MSB,   128 }, // the clock bits do not matter
    };
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        pcbr(p, 0, modes[i].pcbr0);
        ASSERT_TRUE(p->display.format == modes[i].format);
        ASSERT_EQ_INT((int)p->display.stride, (int)modes[i].stride);
        ASSERT_TRUE(p->display.bits == p->dram + 0x10000);
        ASSERT_EQ_INT((int)p->display.width, 640);
        ASSERT_EQ_INT((int)p->display.height, 480);
        assert_backed(p);
    }
    pcbr(p, 1, 0x98); // PCBR1: not the depth
    ASSERT_TRUE(p->display.format == PIXEL_1BPP_MSB);
    pcbr(p, 0, 0x06); // PrimaryInit's ACDC probe: no depth
    ASSERT_TRUE(p->display.format == PIXEL_1BPP_MSB);
    regs_free(p);
    free(p->regs);
    free_card(p);
}

// Load a CRTC register the way the video driver does: 12 bits through the
// serial latch, high bit first, then the register's strobe.
static void crtc(display_card_824gc_priv_t *p, unsigned reg, uint16_t v) {
    for (int bit = 11; bit >= 0; bit--)
        gc_write(p, GC824_REG_SYNC_HB, (uint32_t)(v >> bit) << 31, 4);
    gc_write(p, GC824_REG_CRTC + 4 * reg, 0, 4);
}

// The raster an encoder shows is the one the CRTC is loaded with, taken with
// the command that ends the set; another monitor's timing is not shown.
TEST(the_crtc_chooses_an_encoders_raster) {
    display_card_824gc_priv_t *p = make_card();
    p->regs = calloc(GC824_REG_PAGES, sizeof *p->regs);
    gc_set_config(p, gc824_config(4)); // the NTSC encoder's 512x384
    pcbr(p, 0, 0x98);
    crtc(p, GC824_CRTC_HACTIVE, 0x27E);
    crtc(p, GC824_CRTC_VACTIVE, 0x1E1);
    ASSERT_EQ_INT((int)p->display.width, 512); // not before the command
    crtc(p, GC824_CRTC_VBL_CTL, 1);
    ASSERT_EQ_INT((int)p->display.width, 640);
    ASSERT_EQ_INT((int)p->display.height, 480);
    ASSERT_EQ_INT((int)p->display.stride, 1024);
    ASSERT_TRUE(p->display.bits == p->dram + GC824_FB_OFFSET);
    ASSERT_TRUE(p->display.format == PIXEL_8BPP);
    assert_backed(p);
    crtc(p, GC824_CRTC_HACTIVE, 0x11E); // a 21" monitor's
    crtc(p, GC824_CRTC_VACTIVE, 0x6CC);
    crtc(p, GC824_CRTC_VBL_CTL, 1);
    ASSERT_EQ_INT((int)p->display.width, 640);
    crtc(p, GC824_CRTC_HACTIVE, 0x1FE); // and back
    crtc(p, GC824_CRTC_VACTIVE, 0x1B1);
    crtc(p, GC824_CRTC_VBL_CTL, 1);
    ASSERT_EQ_INT((int)p->display.width, 512);
    ASSERT_EQ_INT((int)p->display.height, 384);
    assert_backed(p);
    regs_free(p);
    free(p->regs);
    free_card(p);
}

// A monochrome monitor shows the blue output, which is all its driver loads.
TEST(a_monochrome_monitor_shows_the_blue_output) {
    display_card_824gc_priv_t *p = make_card();
    p->regs = calloc(GC824_REG_PAGES, sizeof *p->regs);
    for (int mono = 0; mono < 2; mono++) {
        p->mono = mono;
        gc_write(p, GC824_REG_ACDC_ADDR, 7, 1);
        gc_write(p, GC824_REG_ACDC_DATA, 0x00, 1);
        gc_write(p, GC824_REG_ACDC_DATA, 0x10, 1);
        gc_write(p, GC824_REG_ACDC_DATA, 0x9A, 1);
        ASSERT_EQ_INT(p->clut[7].r, mono ? 0x9A : 0x00);
        ASSERT_EQ_INT(p->clut[7].g, mono ? 0x9A : 0x10);
        ASSERT_EQ_INT(p->clut[7].b, 0x9A);
    }
    regs_free(p);
    free(p->regs);
    free_card(p);
}

// A same-depth blit source: black draws and white leaves the destination alone
// at every depth, though black is all ones as an index and 0 as a direct pixel.
TEST(a_blit_sources_black_is_its_ink) {
    display_card_824gc_priv_t *p = make_card();
    static const struct {
        pixel_format_t format;
        uint32_t black, white, dst, inverted;
    } depths[] = {
        {PIXEL_8BPP,       0xFF,   0x00,     0x35,     0xCA    },
        {PIXEL_16BPP_555,  0x0000, 0x7FFF,   0x1234,   0x6DCB  },
        {PIXEL_32BPP_XRGB, 0,      0xFFFFFF, 0x123456, 0xEDCBA9},
    };
    for (size_t i = 0; i < sizeof depths / sizeof depths[0]; i++) {
        uint32_t black = depths[i].black, white = depths[i].white, dst = depths[i].dst;
        p->display.format = depths[i].format;
        uint32_t m = gc_colour_mask(p);
        ASSERT_EQ_INT((int)(gc_bool_src(p, 0, dst, black) & m), (int)black); // srcCopy
        ASSERT_EQ_INT((int)(gc_bool_src(p, 0, dst, white) & m), (int)white);
        ASSERT_EQ_INT((int)(gc_bool_src(p, 1, dst, black) & m), (int)black); // srcOr
        ASSERT_EQ_INT((int)(gc_bool_src(p, 1, dst, white) & m), (int)dst);
        ASSERT_EQ_INT((int)(gc_bool_src(p, 2, dst, black) & m), (int)depths[i].inverted); // srcXor
        ASSERT_EQ_INT((int)(gc_bool_src(p, 2, dst, white) & m), (int)dst);
        ASSERT_EQ_INT((int)(gc_bool_src(p, 3, dst, black) & m), (int)white); // srcBic
        ASSERT_EQ_INT((int)(gc_bool_src(p, 3, dst, white) & m), (int)dst);
    }
    free_card(p);
}

int main(void) {
    RUN(a_legal_direct_mode_is_scanned_from_dram);
    RUN(a_raster_past_the_dram_is_refused);
    RUN(an_undecodable_depth_is_refused);
    RUN(the_ramdac_depth_is_scanned);
    RUN(the_crtc_chooses_an_encoders_raster);
    RUN(a_monochrome_monitor_shows_the_blue_output);
    RUN(a_blit_sources_black_is_its_ink);
    return 0;
}
